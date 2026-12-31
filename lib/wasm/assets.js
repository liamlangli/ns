Object.assign(NSBrowserRuntime.prototype, {
  storedFile(path) {
    if (this.virtualFiles.has(path)) {
      const value = this.virtualFiles.get(path);
      return value instanceof Uint8Array ? textDecoder.decode(value) : value;
    }
    try {
      const value = globalThis.localStorage?.getItem?.(`ns:file:${path}`);
      return value === null || value === undefined ? null : value;
    } catch (_) {
      return null;
    }
  },

  storeFile(path, value) {
    const text = String(value);
    this.virtualFiles.set(path, text);
    try { globalThis.localStorage?.setItem?.(`ns:file:${path}`, text); } catch (_) { /* storage is optional */ }
  },

  storedBytes(path) {
    const value = this.virtualFiles.get(path);
    if (value instanceof Uint8Array) return value;
    if (typeof value === "string") return textEncoder.encode(value);
    try {
      const encoded = globalThis.localStorage?.getItem?.(`ns:bytes:${path}`);
      if (encoded) return Uint8Array.from(atob(encoded), ch => ch.charCodeAt(0));
    } catch (_) { /* storage is optional */ }
    const text = this.storedFile(path);
    return text === null ? null : textEncoder.encode(text);
  },

  storeBytes(path, value) {
    const bytes = Uint8Array.from(value);
    this.virtualFiles.set(path, bytes);
    try {
      let binary = "";
      for (let offset = 0; offset < bytes.length; offset += 0x8000) {
        binary += String.fromCharCode(...bytes.subarray(offset, offset + 0x8000));
      }
      globalThis.localStorage?.setItem?.(`ns:bytes:${path}`, btoa(binary));
    } catch (_) { /* storage is optional */ }
  },

  async preloadFiles(paths = [], { cache = "no-store", onAssetLoaded, onAssetProgress } = {}) {
    await Promise.all(Array.from(paths, async asset => {
      const compressed = typeof asset !== "string";
      const path = compressed ? asset.url : asset;
      const name = compressed ? asset.path : path.replace(/^\.\//, "");
      const response = await fetch(path, { cache });
      if (!response.ok) throw new Error(`failed to load asset ${path}: ${response.status}`);
      const encoding = response.headers.get("Content-Encoding");
      const total = !encoding || encoding === "identity" ? Number(response.headers.get("Content-Length")) : 0;
      let data = response;
      if (onAssetProgress && total > 0 && response.body && typeof TransformStream === "function") {
        let received = 0;
        onAssetProgress(path, received, total);
        data = new Response(response.body.pipeThrough(new TransformStream({
          transform(chunk, controller) {
            received += chunk.byteLength;
            onAssetProgress(path, received, total);
            controller.enqueue(chunk);
          },
        })));
      }
      const bytes = compressed
        ? await this.inflateAsset(data, path, asset.gzipBytes)
        : new Uint8Array(await data.arrayBuffer());
      this.virtualFiles.set(name, bytes);
      if (path.endsWith(".anim") && bytes.length > 32 && typeof DecompressionStream === "function") {
        const stream = new Blob([bytes.subarray(32)]).stream().pipeThrough(new DecompressionStream("gzip"));
        const decoded = new Uint8Array(await new Response(stream).arrayBuffer());
        this.predecodedGzip.push({ encoded: bytes.slice(32), decoded });
      }
      if (name.endsWith(".nsfont") && bytes.length >= 32 &&
          bytes[0] === 0x4e && bytes[1] === 0x53 && bytes[2] === 0x46 && bytes[3] === 0x54 &&
          typeof DecompressionStream === "function") {
        const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
        const flags = dv.getUint16(6, true);
        const storedSize = dv.getUint32(24, true);
        if ((flags & 1) !== 0 && storedSize > 0 && 32 + storedSize <= bytes.length) {
          const slice = bytes.subarray(32, 32 + storedSize);
          const stream = new Blob([slice]).stream().pipeThrough(new DecompressionStream("deflate"));
          const decoded = new Uint8Array(await new Response(stream).arrayBuffer());
          this.predecodedZlib.push({ encoded: slice.slice(), decoded });
        }
      }
      if (name.endsWith(".glb")) await this.predecodeGLBImage(name, bytes);
      if (/\.(jpg|jpeg|png|webp)$/i.test(name)) await this.predecodeImage(name, bytes);
      onAssetLoaded?.(path);
    }));
  },

  async inflateAsset(response, url, size) {
    if (!Number.isSafeInteger(size) || size <= 0) throw new Error(`invalid decoded asset size: ${url}`);
    const bytes = new Uint8Array(size);
    const reader = response.body.pipeThrough(new DecompressionStream("gzip")).getReader();
    let offset = 0;
    try {
      for (;;) {
        const { value, done } = await reader.read();
        if (done) break;
        if (value.length > size - offset) throw new Error(`decoded asset is larger than expected: ${url}`);
        bytes.set(value, offset);
        offset += value.length;
      }
    } catch (error) {
      await reader.cancel().catch(() => {});
      throw error;
    } finally {
      reader.releaseLock();
    }
    if (offset !== size) throw new Error(`decoded asset is smaller than expected: ${url}`);
    return bytes;
  },

  parseGLB(bytes) {
    if (bytes.length < 20 || new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength).getUint32(0, true) !== 0x46546c67) return null;
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    let offset = 12, jsonBytes = null, data = new Uint8Array();
    while (offset + 8 <= bytes.length) {
      const length = view.getUint32(offset, true), type = view.getUint32(offset + 4, true);
      const chunk = bytes.slice(offset + 8, offset + 8 + length);
      if (type === 0x4e4f534a) jsonBytes = chunk;
      if (type === 0x004e4942) data = chunk;
      offset += 8 + length;
    }
    if (!jsonBytes) return null;
    const text = textDecoder.decode(jsonBytes).replace(/[\u0000\s]+$/, "");
    return { json: JSON.parse(text), jsonBytes, data, image: null };
  },

  glbAccessor(glb, index) {
    const accessor = glb.json.accessors?.[Number(index)];
    if (!accessor) return new Float32Array();
    const bufferView = glb.json.bufferViews?.[accessor.bufferView];
    if (!bufferView) return new Float32Array();
    const components = { SCALAR: 1, VEC2: 2, VEC3: 3, VEC4: 4, MAT4: 16 }[accessor.type] || 1;
    const info = {
      5120: [1, "getInt8", true], 5121: [1, "getUint8", true],
      5122: [2, "getInt16", true], 5123: [2, "getUint16", true],
      5125: [4, "getUint32", true], 5126: [4, "getFloat32", false],
    }[accessor.componentType];
    if (!info) return new Float32Array();
    const [size, getter, integer] = info;
    const stride = bufferView.byteStride || size * components;
    const base = (bufferView.byteOffset || 0) + (accessor.byteOffset || 0);
    const result = new Float64Array(accessor.count * components);
    const view = new DataView(glb.data.buffer, glb.data.byteOffset, glb.data.byteLength);
    for (let item = 0; item < accessor.count; item++) {
      for (let component = 0; component < components; component++) {
        let value = view[getter](base + item * stride + component * size, true);
        if (accessor.normalized && integer) {
          const signed = accessor.componentType === 5120 || accessor.componentType === 5122;
          const bits = size * 8;
          value = signed ? Math.max(-1, value / (2 ** (bits - 1) - 1)) : value / (2 ** bits - 1);
        }
        result[item * components + component] = value;
      }
    }
    return result;
  },

  // lib/io.ns::io_image - three counts and the pixel array's handle - expanded
  // to the four channels every consumer here works in.
  readIOImage(pointer) {
    if (!pointer || !this.memory) return null;
    const view = this.view();
    const width = view.getInt32(Number(pointer), true);
    const height = view.getInt32(Number(pointer) + 4, true);
    const channels = view.getInt32(Number(pointer) + 8, true);
    if (width <= 0 || height <= 0 || channels < 1 || channels > 4) return null;
    const source = this.readBytes(view.getUint32(Number(pointer) + 12, true));
    const pixels = width * height;
    if (source.length < pixels * channels) return null;
    const rgba = new Uint8Array(pixels * 4);
    for (let index = 0; index < pixels; index++) {
      const base = index * channels;
      rgba[index * 4] = source[base];
      rgba[index * 4 + 1] = channels > 1 ? source[base + 1] : source[base];
      rgba[index * 4 + 2] = channels > 2 ? source[base + 2] : source[base];
      rgba[index * 4 + 3] = channels > 3 ? source[base + 3] : 255;
    }
    return { width, height, rgba };
  },

  // A decoded image as something drawImage takes. A canvas is not an <img>, so
  // it carries the two properties the paint path tests before it draws.
  imageFromPixels(image) {
    if (typeof document?.createElement !== "function") return null;
    const canvas = document.createElement("canvas");
    canvas.width = image.width;
    canvas.height = image.height;
    const context = canvas.getContext("2d");
    if (!context) return null;
    if (image.bitmap && !image.rgba) {
      context.drawImage(image.bitmap, 0, 0);
    } else {
      context.putImageData(new ImageData(new Uint8ClampedArray(image.rgba), image.width, image.height), 0, 0);
    }
    canvas.complete = true;
    canvas.naturalWidth = image.width;
    canvas.naturalHeight = image.height;
    return canvas;
  },

  async predecodeGLBImage(path, bytes) {
    const glb = this.parseGLB(bytes);
    const images = glb?.json.images || [];
    if (!images.length || typeof createImageBitmap !== "function") return;
    const decodedList = [];
    for (let i = 0; i < images.length; i++) {
      const image = images[i];
      const bufferView = image && glb.json.bufferViews?.[image.bufferView];
      if (!bufferView) { decodedList.push(null); continue; }
      const encoded = glb.data.slice(bufferView.byteOffset || 0, (bufferView.byteOffset || 0) + bufferView.byteLength);
      const bitmap = await createImageBitmap(new Blob([encoded], { type: image.mimeType || "image/png" }));
      const canvas = document.createElement("canvas");
      canvas.width = bitmap.width; canvas.height = bitmap.height;
      const context = canvas.getContext("2d", { willReadFrequently: true });
      context.drawImage(bitmap, 0, 0);
      const rgba = new Uint8Array(context.getImageData(0, 0, bitmap.width, bitmap.height).data);
      decodedList.push({ width: bitmap.width, height: bitmap.height, rgba });
      bitmap.close?.();
    }
    this.decodedGLBImages.set(path, decodedList);
    if (decodedList[0]) this.decodedImages.set(path, decodedList[0]);
  },

  releaseDecodedBitmap(decoded) {
    if (!decoded) return;
    decoded.bitmap?.close?.();
    decoded.bitmap = null;
    if (!decoded.rgba) {
      for (const [k, v] of this.decodedImages) {
        if (v === decoded) this.decodedImages.delete(k);
      }
    }
  },

  ensureImageRGBA(decoded) {
    if (!decoded) return null;
    if (decoded.rgba) return decoded.rgba;
    if (!decoded.bitmap || typeof document?.createElement !== "function") return null;
    const canvas = document.createElement("canvas");
    canvas.width = decoded.width;
    canvas.height = decoded.height;
    const context = canvas.getContext("2d", { willReadFrequently: true });
    if (!context) return null;
    context.drawImage(decoded.bitmap, 0, 0);
    decoded.rgba = new Uint8Array(context.getImageData(0, 0, decoded.width, decoded.height).data);
    this.releaseDecodedBitmap(decoded);
    return decoded.rgba;
  },

  async predecodeImage(path, bytes) {
    if (typeof createImageBitmap !== "function") return;
    const type = path.endsWith(".png") ? "image/png" : path.endsWith(".webp") ? "image/webp" : "image/jpeg";
    if (this.directBitmapUpload) {
      const bitmap = await createImageBitmap(new Blob([bytes], { type }), { premultiplyAlpha: "none", colorSpaceConversion: "none" });
      this.decodedImages.set(path, { width: bitmap.width, height: bitmap.height, bitmap, rgba: null });
      return;
    }
    const bitmap = await createImageBitmap(new Blob([bytes], { type }));
    const canvas = document.createElement("canvas");
    canvas.width = bitmap.width;
    canvas.height = bitmap.height;
    const context = canvas.getContext("2d", { willReadFrequently: true });
    context.drawImage(bitmap, 0, 0);
    const rgba = new Uint8Array(context.getImageData(0, 0, bitmap.width, bitmap.height).data);
    this.decodedImages.set(path, { width: bitmap.width, height: bitmap.height, rgba });
    bitmap.close?.();
  },
});
