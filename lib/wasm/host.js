Object.assign(NSBrowserRuntime.prototype, {
  wasm(name, a) {
    if (name === "strcat") return this.writeString(this.readString(a[0]) + this.readString(a[1]));
    // A float in a format string prints with two decimals, as `ns run` does.
    if (name === "ftos") return this.writeString(Number(a[0]).toFixed(2));
    if (name === "itos" || name === "utos") return this.writeString(BigInt(a[0]).toString());
    if (name === "btos") return this.writeString(a[0] ? "true" : "false");
    throw new Error(`unsupported Nano Script Wasm helper ${name}`);
  },

  net(name) {
    if (name === "net_close" || name === "net_set_nonblocking" || name === "net_udp_set_broadcast") return 0;
    if (name === "net_recv_try") return 0;
    if (name === "net_buf_read") return 0;
    if (name === "net_udp_sender_address_byte" || name === "net_udp_sender_port") return 0;
    return -1;
  },

  storageKey(key) { return `ns:storage:${this.storageApp}:${key}`; },

  storageValue(key) {
    if (this.storageValues.has(key)) return this.storageValues.get(key);
    try {
      const raw = globalThis.localStorage?.getItem?.(this.storageKey(key));
      return raw === null || raw === undefined ? undefined : JSON.parse(raw);
    } catch (_) { return undefined; }
  },

  setStorageValue(key, value) {
    this.storageValues.set(key, value);
    try { globalThis.localStorage?.setItem?.(this.storageKey(key), JSON.stringify(value)); } catch (_) { /* optional */ }
    return 1;
  },

  cacheKey(name, hash) { return `${name}:${BigInt(hash).toString(16)}`; },

  storage(name, a) {
    if (name === "storage_init") { this.storageApp = this.readString(a[0]) || "ns"; return 1; }
    if (name === "storage_last_error") return this.writeString(this.storageError);
    if (name.startsWith("storage_kv_set_")) {
      const key = this.readString(a[0]);
      const value = name.endsWith("str") ? { type: "str", value: this.readString(a[1]) } :
        name.endsWith("i64") ? { type: "i64", value: BigInt(a[1]).toString() } :
        name.endsWith("bool") ? { type: "bool", value: !!a[1] } : { type: "f64", value: Number(a[1]) };
      return this.setStorageValue(key, value);
    }
    if (name.startsWith("storage_kv_get_")) {
      const value = this.storageValue(this.readString(a[0]));
      if (!value) return name.endsWith("str") ? a[1] : a[1];
      if (name.endsWith("str")) return this.writeString(String(value.value));
      if (name.endsWith("i64")) return BigInt(value.value);
      if (name.endsWith("bool")) return value.value ? 1 : 0;
      return Number(value.value);
    }
    if (name === "storage_kv_remove") {
      const key = this.readString(a[0]); this.storageValues.delete(key);
      try { globalThis.localStorage?.removeItem?.(this.storageKey(key)); } catch (_) { /* optional */ }
      return 1;
    }
    if (name === "storage_kv_sync") return 1;
    if (name === "storage_cache_hash_str") {
      let hash = 1469598103934665603n;
      for (const byte of textEncoder.encode(this.readString(a[0]))) hash = BigInt.asUintN(64, (hash ^ BigInt(byte)) * 1099511628211n);
      return hash;
    }
    if (name === "storage_cache_path") return this.writeString(`.ns-cache/${this.cacheKey(this.readString(a[0]), a[1])}`);
    if (name === "storage_cache_has") return this.storageCache.has(this.cacheKey(this.readString(a[0]), a[1])) ? 1 : 0;
    if (name === "storage_cache_size") return this.storageCache.get(this.cacheKey(this.readString(a[0]), a[1]))?.length ?? -1;
    if (name === "storage_cache_read") {
      const bytes = this.storageCache.get(this.cacheKey(this.readString(a[0]), a[1]));
      if (!bytes || bytes.length > Number(a[3])) return -1;
      return this.writeArray(a[2], bytes, "u8", Number(a[3]));
    }
    if (name === "storage_cache_write") {
      this.storageCache.set(this.cacheKey(this.readString(a[0]), a[1]), Uint8Array.from(this.readBytes(a[2], Number(a[3]))));
      return 1;
    }
    if (name === "storage_cache_adopt") {
      const bytes = this.storedBytes(this.readString(a[2]));
      if (!bytes) return 0;
      this.storageCache.set(this.cacheKey(this.readString(a[0]), a[1]), Uint8Array.from(bytes));
      return 1;
    }
    if (name === "storage_cache_remove") {
      const prefix = `${this.readString(a[0])}:`;
      for (const key of this.storageCache.keys()) if (key.startsWith(prefix)) this.storageCache.delete(key);
      return 1;
    }
    if (name === "storage_db_open" || name === "storage_db_prepare") return this.allocStruct(8);
    if (name === "storage_db_exec") { this.storageError = "structured storage is unavailable in the browser"; return 0; }
    if (name === "storage_stmt_step") return -1;
    if (name === "storage_stmt_column_i64") return 0n;
    if (name === "storage_stmt_column_blob_size" || name === "storage_stmt_column_blob") return 0;
    if (name.startsWith("storage_stmt_bind_")) return 0;
    if (name === "storage_stmt_reset" || name === "storage_stmt_clear_bindings") return 0;
    if (name === "storage_db_close" || name === "storage_stmt_finalize") return;
    throw new Error(`browser storage backend does not implement ${name}`);
  },

  compress(name, a) {
    if (name.endsWith("_bound")) return Number(a[0]) + 64;
    if (name === "compress_gzip_decoded_size") {
      const bytes = this.readBytes(a[0], Number(a[1]));
      if (bytes.length < 4) return -3;
      return new DataView(bytes.buffer, bytes.byteOffset + bytes.length - 4, 4).getUint32(0, true);
    }
    if (name === "compress_gzip_inflate") {
      const encoded = this.readBytes(a[0], Number(a[1]));
      const found = this.predecodedGzip.find(item => item.encoded.length === encoded.length &&
        item.encoded.every((byte, index) => byte === encoded[index]));
      if (!found || found.decoded.length > Number(a[3])) return -3;
      return this.writeArray(a[2], found.decoded, "u8", Number(a[3]));
    }
    if (name.endsWith("_decode") || name.endsWith("_encode") || name.endsWith("_deflate")) return -5;
    return -5;
  },

  io(name, a) {
    const handle = value => this.nextIOHandle++ && this.nextIOHandle - 1;
    // A browser has no encoder to write a PNG with and nowhere to put the file
    // if it had one, so the image is kept decoded under the path it was saved
    // to. That is the form the one reader of a saved image wants anyway:
    // ui_atlas_load picks it up from here, which is what lets a program that
    // rasterizes its own icons and loads them back as an atlas - a round trip
    // through the file system on a desktop - work unchanged in a tab.
    if (name === "io_load_image") {
      const path = this.readString(a[0]);
      const decoded = this.decodedImages.get(path);
      if (!path || !decoded) return 0;
      const pointer = this.allocStruct(16);
      const view = this.view();
      view.setInt32(pointer, decoded.width, true);
      view.setInt32(pointer + 4, decoded.height, true);
      view.setInt32(pointer + 8, 4, true);
      this.loadedImages.set(pointer, decoded);
      return pointer;
    }
    if (name === "io_image_copy_data") {
      const decoded = this.loadedImages.get(Number(a[0]));
      const pixels = decoded?.rgba || new Uint8Array();
      return this.writeArray(a[1], pixels, "u8", Number(a[2]));
    }
    if (name === "io_image_destroy") {
      this.loadedImages.delete(Number(a[0]));
      return;
    }
    if (name === "io_save_image") {
      const path = this.readString(a[0]);
      const image = this.readIOImage(a[1]);
      if (!path || !image) return 0;
      this.decodedImages.set(path, image);
      return 1;
    }
    if (name === "io_glb_read") {
      const path = this.readString(a[0]), glb = this.parseGLB(this.storedBytes(path) || new Uint8Array());
      if (!glb) return 0n;
      glb.path = path;
      glb.images = this.decodedGLBImages.get(path) || [];
      glb.image = glb.images[0] || this.decodedImages.get(path) || null;
      const id = handle(glb); this.glbs.set(id, glb); return BigInt(id);
    }
    if (name === "io_glb_valid") return this.glbs.has(Number(a[0])) ? 1 : 0;
    if (name === "io_glb_json_size") return this.glbs.get(Number(a[0]))?.jsonBytes.length || 0;
    if (name === "io_glb_data_size") return this.glbs.get(Number(a[0]))?.data.length || 0;
    if (name === "io_glb_copy_json" || name === "io_glb_copy_data") {
      const glb = this.glbs.get(Number(a[0]));
      const bytes = name.endsWith("json") ? glb?.jsonBytes : glb?.data;
      return bytes ? this.writeArray(a[1], bytes, "u8", Number(a[2])) : 0;
    }
    if (name === "io_glb_image_count") return this.glbs.get(Number(a[0]))?.json.images?.length || 0;
    if (name === "io_glb_image_width") return this.glbs.get(Number(a[0]))?.images?.[Number(a[1])]?.width || 0;
    if (name === "io_glb_image_height") return this.glbs.get(Number(a[0]))?.images?.[Number(a[1])]?.height || 0;
    if (name === "io_glb_copy_image") {
      const img = this.glbs.get(Number(a[0]))?.images?.[Number(a[1])];
      const values = img?.rgba || new Uint8Array();
      return values.length ? this.writeArray(a[2], values, "u8", Number(a[3])) : 0;
    }
    if (name === "io_glb_destroy") { this.glbs.delete(Number(a[0])); return; }
    if (name === "io_glb_mesh_read") {
      const glb = this.glbs.get(Number(a[0]));
      const primitive = glb?.json.meshes?.[Number(a[1])]?.primitives?.[Number(a[2])];
      if (!glb || !primitive) return 0n;
      const material = glb.json.materials?.[primitive.material];
      const texIndex = material?.pbrMetallicRoughness?.baseColorTexture?.index;
      const sourceIndex = texIndex !== undefined ? glb.json.textures?.[texIndex]?.source : undefined;
      const image = sourceIndex !== undefined ? (glb.images?.[sourceIndex] || null) : null;
      const id = handle(primitive); this.meshes.set(id, { glb, primitive, image }); return BigInt(id);
    }
    const mesh = this.meshes.get(Number(a[0]));
    if (name === "io_glb_mesh_valid") return mesh ? 1 : 0;
    if (name === "io_glb_mesh_vertex_count") return mesh ? this.glbAccessor(mesh.glb, mesh.primitive.attributes.POSITION).length / 3 : 0;
    if (name === "io_glb_mesh_index_count") return mesh ? this.glbAccessor(mesh.glb, mesh.primitive.indices).length : 0;
    if (name === "io_glb_mesh_image_width") return (mesh?.image || mesh?.glb.image)?.width || 0;
    if (name === "io_glb_mesh_image_height") return (mesh?.image || mesh?.glb.image)?.height || 0;
    const copies = {
      io_glb_mesh_copy_positions: ["POSITION", "f32"], io_glb_mesh_copy_normals: ["NORMAL", "f32"],
      io_glb_mesh_copy_texcoords: ["TEXCOORD_0", "f32"], io_glb_mesh_copy_joints: ["JOINTS_0", "i32"],
      io_glb_mesh_copy_weights: ["WEIGHTS_0", "f32"],
    };
    if (copies[name]) {
      if (!mesh) return 0;
      const [attribute, kind] = copies[name];
      const values = this.glbAccessor(mesh.glb, mesh.primitive.attributes[attribute]);
      const typed = kind === "f32" ? Float32Array.from(values) : Int32Array.from(values);
      return this.writeArray(a[1], typed, kind, Number(a[2]));
    }
    if (name === "io_glb_mesh_copy_indices") {
      const values = mesh ? Uint32Array.from(this.glbAccessor(mesh.glb, mesh.primitive.indices)) : new Uint32Array();
      return this.writeArray(a[1], values, "u32", Number(a[2]));
    }
    if (name === "io_glb_mesh_copy_image") {
      const values = (mesh?.image || mesh?.glb.image)?.rgba || new Uint8Array();
      return this.writeArray(a[1], values, "u8", Number(a[2]));
    }
    if (name === "io_glb_mesh_destroy") { this.meshes.delete(Number(a[0])); return; }
    throw new Error(`browser io backend does not implement ${name}`);
  },

  std(name, a) {
    if (name === "print") { console.log(this.readString(a[0]).replace(/\n$/, "")); return; }
    if (name === "open") {
      const path = this.readString(a[0]), mode = this.readString(a[1]);
      const current = this.storedFile(path);
      if (mode.includes("r") && current === null) return 0n;
      const descriptor = this.nextFileDescriptor++;
      this.fileDescriptors.set(descriptor, {
        path, mode, text: mode.includes("a") && current !== null ? current : current || "",
      });
      return BigInt(descriptor);
    }
    if (name === "read") {
      const file = this.fileDescriptors.get(Number(a[0]));
      return this.writeString(file?.text || "");
    }
    if (name === "write") {
      const file = this.fileDescriptors.get(Number(a[0]));
      if (!file) return 0n;
      const text = this.readString(a[1]);
      file.text = file.mode.includes("a") ? file.text + text : text;
      return BigInt(textEncoder.encode(text).length);
    }
    if (name === "close") {
      const descriptor = Number(a[0]), file = this.fileDescriptors.get(descriptor);
      if (file?.mode && !file.mode.includes("r")) this.storeFile(file.path, file.text);
      this.fileDescriptors.delete(descriptor);
      return;
    }
    if (UNARY_MATH[name]) return UNARY_MATH[name](a[0]);
    if (name === "pow") return Math.pow(a[0], a[1]);
    if (name === "atan2") return Math.atan2(a[0], a[1]);
    if (name === "abs") return Math.abs(a[0]);
    if (name === "min") return Math.min(a[0], a[1]);
    if (name === "max") return Math.max(a[0], a[1]);
    if (name === "ftos" || name === "itos") return this.writeString(a[0]);
    if (name === "stof" || name === "stoi") return Number(this.readString(a[0]));
    if (name === "substr") {
      const descriptor = Number(a[0]) >>> 0, view = this.view();
      const bytes = view.getUint32(descriptor, true), length = view.getUint32(descriptor + 4, true);
      const start = Math.max(0, Math.min(length, Number(a[1])));
      const count = Math.max(0, Math.min(length - start, Number(a[2])));
      return this.writeString(textDecoder.decode(new Uint8Array(this.memory.buffer, bytes + start, count)));
    }
    if (name === "utf8_len") return Array.from(this.readString(a[0])).length;
    if (name === "unescape") return this.writeString(this.readString(a[0]));
    throw new Error(`unsupported portable std import ${name}`);
  },

  os(name, a) {
    const string = value => this.writeString(value);
    if (name === "os_platform") return 0;
    if (name === "os_time") return (globalThis.performance?.now?.() || Date.now()) / 1000;
    if (name === "os_time_ms") return BigInt(Date.now());
    if (name === "os_date_now") {
      const date = new Date(), pointer = this.allocStruct(40), view = this.view();
      const values = [date.getFullYear(), date.getMonth() + 1, date.getDate(), date.getHours(), date.getMinutes(),
        date.getSeconds(), date.getMilliseconds(), 0, 0, -date.getTimezoneOffset()];
      values.forEach((value, index) => view.setInt32(pointer + index * 4, value, true));
      return pointer;
    }
    if (name === "os_cwd") return string("/");
    if (name === "os_env") {
      const key = this.readString(a[0]);
      if (this.env && Object.hasOwn(this.env, key)) return string(this.env[key]);
      return string(key === "HOME" || key === "USERPROFILE" ? "/home/web" : "");
    }
    // A browser bundle is served fresh on every load and never takes patches.
    if (name === "os_patch_version") return 0;
    if (name === "os_patch_label") return string("");
    if (name === "os_make_dirs") return 1;
    if (name === "os_file_size") {
      const value = this.storedBytes(this.readString(a[0]));
      return value === null ? -1n : BigInt(value.length);
    }
    if (name === "os_read_file") return string(this.storedFile(this.readString(a[0])) || "");
    if (name === "os_read_file_bytes") {
      const bytes = this.storedBytes(this.readString(a[0]));
      return bytes === null ? -1n : BigInt(this.writeArray(a[1], bytes, "u8", Number(a[2])));
    }
    if (name === "os_write_file_atomic") {
      this.storeFile(this.readString(a[0]), this.readString(a[1]));
      return 1;
    }
    if (name === "os_write_file_bytes_atomic") {
      this.storeBytes(this.readString(a[0]), this.readBytes(a[1], Number(a[2])));
      return 1;
    }
    if (name === "os_dir_scan") {
      const root = this.readString(a[0]).replace(/\/+$/, "");
      const prefix = `${root}/`;
      this.scanEntries = [...this.virtualFiles.keys()]
        .filter(path => path.startsWith(prefix) && !path.slice(prefix.length).includes("/"))
        .sort()
        .map(path => ({ name: path.slice(prefix.length), path, depth: 0, parent: -1, directory: false }));
      return this.scanEntries.length;
    }
    if (name === "os_entry_name") return string(this.scanEntries[Number(a[0])]?.name || "");
    if (name === "os_entry_path") return string(this.scanEntries[Number(a[0])]?.path || "");
    if (name === "os_entry_depth") return this.scanEntries[Number(a[0])]?.depth ?? 0;
    if (name === "os_entry_parent") return this.scanEntries[Number(a[0])]?.parent ?? -1;
    if (name === "os_entry_is_dir") return this.scanEntries[Number(a[0])]?.directory ? 1 : 0;
    if (name === "os_watch_start") return 1;
    if (name === "os_watch_poll") return 0;
    if (name === "os_watch_stop") return;
    if (name === "os_open_folder_dialog") return string("");
    if (name === "os_launch_ns_project") return 0;
    throw new Error(`browser OS backend does not implement ${name}`);
  },
});
