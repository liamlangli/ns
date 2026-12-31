// Nanoscript browser middleware runtime core (ABI, linear memory, handles).
// `ns build` scans the compiled .wasm import section and assembles only the
// needed modules from lib/wasm/*.js into a single <bundle>/ns-wasm.js.

// An NS string is a UTF-8 slice. Preserve a leading U+FEFF through substr,
// concatenation and FFI just like every other code point.
const textDecoder = new TextDecoder("utf-8", { ignoreBOM: true });
const textEncoder = new TextEncoder();
const UNARY_MATH = {
  sin: Math.sin, cos: Math.cos, tan: Math.tan, asin: Math.asin,
  acos: Math.acos, atan: Math.atan, sqrt: Math.sqrt, floor: Math.floor,
  ceil: Math.ceil, round: Math.round, exp: Math.exp, exp2: x => Math.pow(2, x), log: Math.log, log2: Math.log2,
};

function align(value, n) { return Math.ceil(value / n) * n; }

// The wasm32 struct layout a browser target compiles to: fields are laid out in
// declaration order, each aligned to its own size capped at four bytes. Strings,
// arrays and function values are four-byte handles, an `any` handle takes eight,
// a bool takes a four-byte slot, and f64 keeps its eight-byte payload at
// four-byte alignment. `ns build` gives lib structs this same layout rather than
// the C layout of the host that compiled the bundle, because nothing allocates
// them natively here (see ns_ssa_native_struct).

// lib/view.ns::view.
const VIEW = Object.freeze({
  size: 172, title: 0, width: 4, height: 8, framebufferWidth: 12,
  framebufferHeight: 16, mouseX: 20, mouseY: 28, scrollX: 36, scrollY: 44,
  mouseDown: 52, mousePressed: 56, mouseReleased: 60,
  rightDown: 64, rightPressed: 68, rightReleased: 72,
  middleDown: 76, middlePressed: 80, middleReleased: 84,
  displayRatio: 88, uiScale: 96,
  safeAreaTop: 104, safeAreaRight: 112, safeAreaBottom: 120, safeAreaLeft: 128,
  nativeWindow: 136, gpuDevice: 144,
  captureRequired: 152, captureStarted: 156,
});

// Texture ids 0..2 are the white and font textures a renderer reserves;
// application atlases start after them.
const UI_FIRST_ATLAS = 3;

class NSBrowserRuntime {
  constructor(canvas) {
    this.canvas = canvas;
    this.instance = null;
    this.memory = null;
    this.adapter = null;
    this.device = null;
    this.context = null;
    this.uiContext = null;
    // The canvas the ui module paints on. It is the application canvas itself
    // unless WebGPU already holds that one's context; see initializeCanvasUI.
    this.uiCanvas = null;
    // Whether the loaded module imports `gpu`, which decides what a device
    // request is asking about; see hasDevice.
    this.usesGPU = false;
    this.format = "rgba8unorm";
    this.configuredDevice = null;
    this.configuredFormat = "";
    this.resources = new Map();
    this.nextHandle = 1;
    this.commandEncoder = null;
    this.pass = null;
    this.boundPipeline = null;
    this.boundBindGroup = null;
    this.boundIndexBuf = null;
    this.boundIndexFmt = "";
    this.boundIndexOff = -1;
    this.currentShader = 0;
    this.currentState = 0;
    this.currentRoot = 0n;
    this.currentRootSize = 0;
    this.currentRootWords = new Float32Array(4);
    this.activeSampleCount = 1;
    this.defaultSampler = null;
    this.nearestSampler = null;
    this.shadowSampler = null;
    this.rg11Storage = false;
    this.rg11Renderable = false;
    this.gpuErrorLogged = false;
    this.frameBuffers = [];
    this.frameRootPages = [];
    this.frameIndex = 0;
    this.frameBindGroups = [new Map(), new Map(), new Map()];
    this.bindGroupLayouts = new WeakMap();
    this.pipelineIds = new WeakMap();
    this.nextPipelineId = 1;
    this.shaderModuleCache = new Map();
    this.shaderModuleIds = new WeakMap();
    this.nextShaderModuleId = 1;
    this.stateCache = new Map();
    this.renderPipelineCache = new Map();
    this.renderPipelinePending = new Map();
    this.computePipelineCache = new Map();
    this.computePipelinePending = new Map();
    this.pipelineTasks = [];
    this.pipelineTasksByKey = new Map();
    this.pipelineQueue = [];
    this.pipelineInFlight = 0;
    this.pipelineConcurrency = Math.max(2, Math.min(8, Math.floor((globalThis.navigator?.hardwareConcurrency || 8) * 0.75)));
    this.autoPrewarmCompute = true;
    this.activePassFormatKey = "";
    this.onPipelineProgress = null;
    this.profileEnabled = true;
    this.profileEntries = [];
    this.profileEntriesByKey = new Map();
    this.profileStats = {
      shaderModuleHits: 0,
      shaderModuleMisses: 0,
      pipelineHits: 0,
      pipelineMisses: 0,
      promiseReuses: 0,
      syncFallbacks: 0,
      totalCompileMs: 0,
      wallCompileStartMs: -1,
      wallCompileEndMs: -1,
      firstUseWaitMs: 0,
      bootStartMs: typeof performance !== "undefined" ? performance.now() : Date.now(),
      firstFrameCommitMs: -1,
      firstFrameReadyMs: -1,
      firstFrameQueueMs: -1,
      firstFrameSubmitted: false,
    };
    this.framedBuffers = new Map();
    this.shaders = new Map();
    this.currentMesh = 0;
    this.views = new Map();
    this.activeView = 0;
    this.viewEventsInstalled = false;
    this._viewBuf = null;
    this._view = null;
    this.lastClientW = -1;
    this.lastClientH = -1;
    this.lastDpr = -1;
    this.safeAreaDirty = true;
    this._storageSlotCount = -1;
    this.keysDown = new Set();
    this.keyPresses = new Map();
    this.clipboard = "";
    this.closed = false;
    this.uiRenderers = new Map();
    this.uiWidgetLayers = new Map();
    this.uiStatics = new Map();
    this.uiAtlases = new Map();
    this.nextUIAtlas = UI_FIRST_ATLAS;
    this.uiBatches = new Map();
    this.nextUIBatch = 1;
    this.virtualFiles = new Map();
    this.fileDescriptors = new Map();
    this.nextFileDescriptor = 1;
    this.scanEntries = [];
    this.predecodedGzip = [];
    this.predecodedZlib = [];
    this.decodedImages = new Map();
    this.decodedGLBImages = new Map();
    this.loadedImages = new Map();
    this.directBitmapUpload = false;
    this.pendingBitmapUploads = null;
    this.glbs = new Map();
    this.meshes = new Map();
    this.nextIOHandle = 1;
    this.audioContext = null;
    this.audioMasterGain = null;
    this.audioMasterVolume = 1;
    this.audioHandles = new Map();
    this.nextAudioHandle = 1;
    this.audioError = "";
    this.canvas?.addEventListener?.("contextmenu", event => event.preventDefault?.());
    this.canvas?.addEventListener?.("pointerdown", () => this.unlockAudio?.());
  }

  view() {
    const buffer = this.memory.buffer;
    if (this._viewBuf !== buffer) {
      this._viewBuf = buffer;
      this._view = new DataView(buffer);
    }
    return this._view;
  }

  readString(pointer) {
    const p = Number(pointer) >>> 0;
    if (!p || !this.memory) return "";
    const view = this.view();
    const bytes = view.getUint32(p, true);
    const length = view.getUint32(p + 4, true);
    return textDecoder.decode(new Uint8Array(this.memory.buffer, bytes, length));
  }

  writeString(value, pinned = false) {
    const bytes = textEncoder.encode(String(value));
    const alloc = (pinned && this.instance.exports.__ns_alloc_pinned) || this.instance.exports.__ns_alloc;
    const descriptor = alloc(bytes.length + 8) >>> 0;
    const data = (descriptor + 8) >>> 0;
    new Uint8Array(this.memory.buffer, data, bytes.length).set(bytes);
    const view = this.view();
    view.setUint32(descriptor, data, true);
    view.setUint32(descriptor + 4, bytes.length, true);
    return descriptor;
  }

  allocStruct(size) {
    const alloc = this.instance.exports.__ns_alloc_pinned || this.instance.exports.__ns_alloc;
    const pointer = alloc(size) >>> 0;
    new Uint8Array(this.memory.buffer, pointer, size).fill(0);
    return pointer;
  }

  readBytes(descriptor, requested = 0) {
    const d = Number(descriptor) >>> 0;
    if (!d || !this.memory) return new Uint8Array();
    const view = this.view();
    const data = view.getUint32(d, true);
    const length = requested || view.getUint32(d + 4, true);
    return new Uint8Array(this.memory.buffer, data, length);
  }

  readF64Array(descriptor, count) {
    const d = Number(descriptor) >>> 0;
    if (!d || !this.memory || count <= 0) return [];
    const data = this.view().getUint32(d, true);
    return Array.from(new Float64Array(this.memory.buffer, data, Number(count)));
  }

  readF32Array(descriptor, count) {
    const d = Number(descriptor) >>> 0;
    if (!d || !this.memory || count <= 0) return [];
    const data = this.view().getUint32(d, true);
    return Array.from(new Float32Array(this.memory.buffer, data, Number(count)));
  }

  readI32Array(descriptor, count) {
    const d = Number(descriptor) >>> 0;
    if (!d || !this.memory || count <= 0) return [];
    const data = this.view().getUint32(d, true);
    return Array.from(new Int32Array(this.memory.buffer, data, Number(count)));
  }

  writeArray(descriptor, values, kind = "u8", capacity = values.length) {
    const d = Number(descriptor) >>> 0;
    if (!d || !this.memory) return 0;
    const pointer = this.view().getUint32(d, true);
    const count = Math.min(Number(capacity), values.length);
    const constructors = { u8: Uint8Array, i32: Int32Array, u32: Uint32Array, f32: Float32Array };
    const ArrayType = constructors[kind] || Uint8Array;
    new ArrayType(this.memory.buffer, pointer, count).set(values.subarray ? values.subarray(0, count) : values.slice(0, count));
    return count;
  }

  addressParts(address) {
    const value = BigInt(address);
    return { id: Number(value >> 32n), offset: Number(value & 0xffffffffn) };
  }

  frameOffset(id, offset, writing) {
    const framed = this.framedBuffers.get(Number(id));
    if (!framed) return offset;
    const section = this.frameIndex % 3;
    if (writing) {
      framed.wroteThisFrame = true;
      framed.lastSection = section;
      return section * framed.stride + offset;
    }
    return (framed.wroteThisFrame ? section : framed.lastSection) * framed.stride + offset;
  }

  put(kind, value) {
    const id = this.nextHandle++;
    this.resources.set(id, { kind, value });
    return id;
  }

  get(id, kind) {
    const resource = this.resources.get(Number(id));
    return resource && (!kind || resource.kind === kind) ? resource.value : null;
  }

  drop(id) { this.resources.delete(Number(id)); }

  // A ui-only application never holds a WebGPU device: the canvas it paints on
  // is what ui_renderer_create asks a view for, so that canvas answers as the
  // device. An application that imports `gpu` is asking about the real device
  // instead, and only the real device answers for it - it has a scene to draw
  // and needs to hear that it cannot.
  hasDevice() {
    return !!(this.device || (!this.usesGPU && this.uiContext));
  }
}
