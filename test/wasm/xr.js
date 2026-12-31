import assert from '/assert.js';
import { NSBrowserRuntime } from '/runtime.js';

globalThis.GPUBufferUsage = { COPY_SRC: 1, COPY_DST: 2, STORAGE: 4, VERTEX: 8, INDEX: 16, INDIRECT: 32, UNIFORM: 64 };
globalThis.GPUTextureUsage = { COPY_DST: 1, COPY_SRC: 2, TEXTURE_BINDING: 4, STORAGE_BINDING: 8, RENDER_ATTACHMENT: 16 };

function makeCanvas() {
  return {
    clientWidth: 640,
    clientHeight: 360,
    width: 0,
    height: 0,
    style: {},
    setAttribute() {},
    addEventListener() {},
    getBoundingClientRect() { return { left: 0, top: 0 }; },
    focus() {},
    getContext() {
      return {
        configure() {},
        getCurrentTexture() { return { width: 640, height: 360, createView() { return { kind: 'canvas' }; } }; },
      };
    },
  };
}

function makeDevice() {
  const passes = [];
  const viewports = [];
  const scissors = [];
  const device = {
    lost: new Promise(() => {}),
    limits: { maxStorageBuffersPerShaderStage: 8, maxBindingsPerBindGroup: 1000 },
    queue: { writeBuffer() {}, submit() {} },
    createBuffer(desc) { return { desc, size: desc.size, destroy() {} }; },
    createTexture(desc) {
      return {
        desc,
        width: desc.size[0],
        height: desc.size[1],
        format: desc.format,
        createView(v) { return { textureDesc: desc, viewDesc: v }; },
        destroy() {},
      };
    },
    createSampler(desc) { return { desc }; },
    createShaderModule(desc) { return { desc }; },
    createRenderPipeline(desc) { return { desc }; },
    createCommandEncoder() {
      return {
        beginRenderPass(desc) {
          passes.push(desc);
          return {
            setViewport(...args) { viewports.push(args); },
            setScissorRect(...args) { scissors.push(args); },
            setPipeline() {},
            setBindGroup() {},
            setStencilReference() {},
            draw() {},
            end() {},
          };
        },
        finish() { return {}; },
      };
    },
  };
  return { device, passes, viewports, scissors };
}

function makeMemory(runtime) {
  runtime.memory = new WebAssembly.Memory({ initial: 2 });
  let heap = 1024;
  runtime.instance = {
    exports: {
      __ns_alloc(size) { const p = heap; heap += Number(size); return p; },
      frame: null,
    },
  };
}

// Column-major perspective matrix for [0, 1] forward-Z (WebGPU WebXR)
function proj01(near, far, px = 1.1, py = 1.2, zx = -0.05, zy = 0.02) {
  const f = far / (near - far);
  const q = (far * near) / (near - far);
  return new Float32Array([
    px, 0, 0, 0,
    0, py, 0, 0,
    zx, zy, f, -1,
    0, 0, q, 0,
  ]);
}

function identityMat(tx = 0, ty = 0, tz = 0) {
  return new Float32Array([
    1, 0, 0, 0,
    0, 1, 0, 0,
    0, 0, 1, 0,
    tx, ty, tz, 1,
  ]);
}

Object.defineProperty(globalThis, 'window', {
  configurable: true,
  value: { devicePixelRatio: 1, addEventListener() {} },
});
Object.defineProperty(globalThis, 'document', {
  configurable: true,
  value: {
    title: 'XR test',
    body: { appendChild() {} },
    createElement() { return { style: { cssText: '' } }; },
  },
});

// 1. Without navigator.xr, immersive & hands report unsupported.
{
  const { device } = makeDevice();
  Object.defineProperty(globalThis, 'navigator', {
    configurable: true,
    value: {
      gpu: {
        async requestAdapter() { return { async requestDevice() { return device; } }; },
        getPreferredCanvasFormat() { return 'bgra8unorm'; },
      },
    },
  });
  delete globalThis.XRGPUBinding;
  delete globalThis.XRWebGLLayer;

  const runtime = new NSBrowserRuntime(makeCanvas());
  makeMemory(runtime);
  assert.equal(await runtime.initializeGPU(), true);
  assert.equal(runtime.viewImport('view_immersive_supported', []), 0);
  assert.equal(runtime.viewImport('view_immersive_status', []), 0);
  assert.equal(runtime.viewImport('view_immersive_eye', []), -1);
  assert.equal(runtime.viewImport('view_immersive_request', [1]), 0);
  assert.equal(runtime.viewImport('view_hands_start', []), -2);
}

// 2. Full WebXR + XRGPUBinding stereo session, side-by-side clear safety,
//    reverse-Z projection conversion, spatial ray pointer, and XRHand joints.
{
  const { device, passes, viewports, scissors } = makeDevice();
  let adapterOptions = null;
  let sessionListeners = new Map();
  let nextXRCallback = null;
  let requestedFeatures = null;
  let renderStateLayers = null;
  let sessionEnded = false;

  const leftHandMap = new Map([
    ['wrist', { joint: 'wrist' }],
    ['index-finger-tip', { joint: 'index-finger-tip' }],
  ]);
  const primaryInput = {
    handedness: 'right',
    targetRayMode: 'tracked-pointer',
    targetRaySpace: { kind: 'ray' },
  };
  const leftHandInput = {
    handedness: 'left',
    targetRayMode: 'tracked-pointer',
    hand: leftHandMap,
  };

  const mockSession = {
    inputSources: [primaryInput, leftHandInput],
    addEventListener(name, fn) {
      const list = sessionListeners.get(name) || [];
      list.push(fn);
      sessionListeners.set(name, list);
    },
    updateRenderState(state) { renderStateLayers = state.layers; },
    async requestReferenceSpace(type) { return { type }; },
    requestAnimationFrame(cb) { nextXRCallback = cb; return 1; },
    async end() {
      sessionEnded = true;
      for (const fn of sessionListeners.get('end') || []) fn();
    },
  };

  const sideBySideTexture = {
    width: 2400,
    height: 1200,
    depthOrArrayLayers: 1,
    format: 'rgba8unorm',
    createView(desc) { return { sideBySide: true, desc }; },
  };

  globalThis.XRGPUBinding = class MockXRGPUBinding {
    constructor(session, dev) {
      assert.equal(session, mockSession);
      assert.equal(dev, device);
    }
    getPreferredColorFormat() { return 'rgba8unorm'; }
    createProjectionLayer(init) { return { kind: 'projection', init }; }
    getViewSubImage(layer, view) {
      assert.equal(layer.kind, 'projection');
      return {
        colorTexture: sideBySideTexture,
        imageIndex: 0,
        viewport: view.eye === 'left'
          ? { x: 0, y: 0, width: 1200, height: 1200 }
          : { x: 1200, y: 0, width: 1200, height: 1200 },
      };
    }
  };

  Object.defineProperty(globalThis, 'navigator', {
    configurable: true,
    value: {
      gpu: {
        async requestAdapter(opts) {
          adapterOptions = opts;
          return { async requestDevice() { return device; } };
        },
        getPreferredCanvasFormat() { return 'bgra8unorm'; },
      },
      xr: {
        async isSessionSupported(mode) { return mode === 'immersive-vr'; },
        async requestSession(mode, opts) {
          assert.equal(mode, 'immersive-vr');
          requestedFeatures = opts;
          return mockSession;
        },
      },
    },
  });

  const runtime = new NSBrowserRuntime(makeCanvas());
  makeMemory(runtime);
  assert.equal(await runtime.initializeGPU(), true);
  assert.deepEqual(adapterOptions, { xrCompatible: true });
  assert.equal(runtime.viewImport('view_immersive_supported', []), 1);

  const viewPtr = runtime.viewImport('view_create', [runtime.writeString('XR Space'), 640, 360]);
  assert.equal(runtime.viewImport('view_immersive_request', [1]), 1);
  assert.equal(runtime.viewImport('view_immersive_status', []), 1);

  // Flush microtasks so async session setup completes.
  await new Promise(r => setTimeout(r, 10));
  assert.equal(runtime.viewImport('view_immersive_status', []), 2);
  assert.equal(runtime.isImmersiveActive(), true);
  assert.deepEqual(requestedFeatures.requiredFeatures, ['webgpu']);
  assert.ok(requestedFeatures.optionalFeatures.includes('hand-tracking'));
  assert.equal(renderStateLayers.length, 1);
  assert.equal(typeof nextXRCallback, 'function');

  // Enable hand tracking.
  assert.equal(runtime.viewImport('view_hands_start', []), 2);

  // Simulate selectstart before frame.
  for (const fn of sessionListeners.get('selectstart') || []) fn({ inputSource: primaryInput });

  const eyeFrames = [];
  runtime.instance.exports.frame = (time, width, height) => {
    const eye = runtime.viewImport('view_immersive_eye', []);
    const eyeX = runtime.viewImport('view_immersive_value', [12]);
    const projC = runtime.viewImport('view_immersive_value', [26]);
    const projQ = runtime.viewImport('view_immersive_value', [30]);
    const headY = runtime.viewImport('view_immersive_value', [45]);

    if (eye === 0) {
      assert.equal(runtime.viewImport('view_hands_snapshot', []), 2);
      assert.equal(runtime.viewImport('view_hand_tracked', [0]), 1);
      assert.equal(runtime.viewImport('view_hand_joint_tracked', [0, 9]), 1);
      assert.ok(Math.abs(runtime.viewImport('view_hand_joint_position', [0, 9, 0]) - (-0.25)) < 1e-6);
      assert.ok(Math.abs(runtime.viewImport('view_hand_joint_position', [0, 9, 1]) - 1.35) < 1e-6);
      assert.ok(Math.abs(runtime.viewImport('view_hand_joint_position', [0, 9, 2]) - (-0.42)) < 1e-6);
      assert.equal(runtime.viewImport('view_hand_tracked', [1]), 0);
    }

    runtime.gpu('gpu_screen_pass_begin_depth', [runtime.writeString('xr eye'), 0, 0, 0, 1, 0]);
    runtime.gpu('gpu_set_scissor', [10, 20, 100, 100]);
    runtime.gpu('gpu_pass_end', []);
    runtime.gpu('gpu_commit', []);
    eyeFrames.push({ eye, width, height, eyeX, projC, projQ, headY });
  };

  const mockFrame = {
    getViewerPose() {
      return {
        transform: { matrix: identityMat(0, 1.65, 0) },
        views: [
          { eye: 'left', transform: { matrix: identityMat(-0.032, 1.65, 0) }, projectionMatrix: proj01(0.1, 100, 1.1, 1.2, -0.05, 0) },
          { eye: 'right', transform: { matrix: identityMat(0.032, 1.65, 0) }, projectionMatrix: proj01(0.1, 100, 1.1, 1.2, 0.05, 0) },
        ],
      };
    },
    getPose(space) {
      if (space === primaryInput.targetRaySpace) {
        return { transform: { matrix: identityMat(0.1, 1.4, -0.2) } };
      }
      return null;
    },
    getJointPose(space) {
      if (space.joint === 'wrist') return { transform: { position: { x: -0.2, y: 1.2, z: -0.3 } } };
      if (space.joint === 'index-finger-tip') return { transform: { position: { x: -0.25, y: 1.35, z: -0.42 } } };
      return null;
    },
  };

  nextXRCallback(16.6, mockFrame);

  assert.equal(eyeFrames.length, 2);
  assert.equal(runtime.viewImport('view_immersive_eye', []), -1);
  assert.equal(eyeFrames[0].eye, 0);
  assert.equal(eyeFrames[1].eye, 1);
  assert.ok(Math.abs(eyeFrames[0].eyeX - (-0.032)) < 1e-5);
  assert.ok(Math.abs(eyeFrames[1].eyeX - 0.032) < 1e-5);
  assert.ok(Math.abs(eyeFrames[0].headY - 1.65) < 1e-5);

  // Verify reverse-Z projection: at near = 0.1 -> depth = 1.0, at far = 100 -> depth = 0.0
  const nearDepth = eyeFrames[0].projQ / 0.1 - eyeFrames[0].projC;
  const farDepth = eyeFrames[0].projQ / 100.0 - eyeFrames[0].projC;
  assert.ok(Math.abs(nearDepth - 1.0) < 1e-5, `expected near depth 1, got ${nearDepth}`);
  assert.ok(Math.abs(farDepth) < 1e-5, `expected far depth 0, got ${farDepth}`);

  // Verify side-by-side color loadOp: eye 0 clears, eye 1 loads (does not wipe eye 0!)
  assert.equal(passes.length, 2);
  assert.equal(passes[0].colorAttachments[0].loadOp, 'clear');
  assert.equal(passes[1].colorAttachments[0].loadOp, 'load');
  assert.deepEqual(viewports[0], [0, 0, 1200, 1200, 0, 1]);
  assert.deepEqual(viewports[1], [1200, 0, 1200, 1200, 0, 1]);
  // Scissor inside XR screen pass is offset by eye viewport origin.
  assert.deepEqual(scissors[1], [10, 20, 100, 100]);
  assert.deepEqual(scissors[3], [1210, 20, 100, 100]);

  // Verify pointer press arrived on view struct.
  assert.equal(runtime.view().getInt32(viewPtr + 56, true), 1); // mousePressed

  // Exit XR cleanly.
  assert.equal(runtime.viewImport('view_immersive_request', [0]), 1);
  await new Promise(r => setTimeout(r, 10));
  assert.equal(sessionEnded, true);
  assert.equal(runtime.viewImport('view_immersive_status', []), 0);
  assert.equal(runtime.isImmersiveActive(), false);
  // View metrics restored to canvas dimensions.
  assert.equal(runtime.view().getInt32(viewPtr + 4, true), 640);
  assert.equal(runtime.view().getInt32(viewPtr + 8, true), 360);
}

// 3. Full WebXR Hand Input Module contract:
//    - all 25 standard XRHandJoint names mapped 1-to-1 to indices 0..24; joints 25..26 untracked
//    - invalid indices, non-finite poses, controller/none/duplicate sources
//    - snapshot freezing per frame and 0.20s staleness expiry
//    - immediate invalidation on view_hands_stop() and removed anchors
//    - starting/running idempotency, failure/stop/retry lifecycle
//    - optionalFeatures fallback, enabledFeatures without 'hand-tracking', missing getJointPose
{
  const EXPECTED_XR_JOINTS = [
    'wrist',
    'thumb-metacarpal',
    'thumb-phalanx-proximal',
    'thumb-phalanx-distal',
    'thumb-tip',
    'index-finger-metacarpal',
    'index-finger-phalanx-proximal',
    'index-finger-phalanx-intermediate',
    'index-finger-phalanx-distal',
    'index-finger-tip',
    'middle-finger-metacarpal',
    'middle-finger-phalanx-proximal',
    'middle-finger-phalanx-intermediate',
    'middle-finger-phalanx-distal',
    'middle-finger-tip',
    'ring-finger-metacarpal',
    'ring-finger-phalanx-proximal',
    'ring-finger-phalanx-intermediate',
    'ring-finger-phalanx-distal',
    'ring-finger-tip',
    'pinky-finger-metacarpal',
    'pinky-finger-phalanx-proximal',
    'pinky-finger-phalanx-intermediate',
    'pinky-finger-phalanx-distal',
    'pinky-finger-tip',
  ];

  const makeMockHand = (tag) => {
    const map = new Map();
    EXPECTED_XR_JOINTS.forEach((joint, idx) => map.set(joint, { tag, joint, idx }));
    return map;
  };

  const makeXRHarness = ({ requestSessionImpl, enabledFeatures = ['local-floor', 'webgpu', 'hand-tracking'] } = {}) => {
    const { device } = makeDevice();
    const sessionListeners = new Map();
    let nextXRCallback = null;
    const requestedCalls = [];
    const session = {
      enabledFeatures,
      inputSources: [],
      addEventListener(name, fn) {
        const list = sessionListeners.get(name) || [];
        list.push(fn);
        sessionListeners.set(name, list);
      },
      updateRenderState() {},
      async requestReferenceSpace(type) { return { type }; },
      requestAnimationFrame(cb) { nextXRCallback = cb; return 1; },
      async end() {
        for (const fn of sessionListeners.get('end') || []) fn();
      },
    };
    globalThis.XRGPUBinding = class {
      getPreferredColorFormat() { return 'rgba8unorm'; }
      createProjectionLayer() { return { kind: 'projection' }; }
      getViewSubImage() {
        return {
          colorTexture: { width: 640, height: 360, depthOrArrayLayers: 1, format: 'rgba8unorm', createView() { return {}; } },
          imageIndex: 0,
          viewport: { x: 0, y: 0, width: 640, height: 360 },
        };
      }
    };
    Object.defineProperty(globalThis, 'navigator', {
      configurable: true,
      value: {
        gpu: {
          async requestAdapter() { return { async requestDevice() { return device; } }; },
          getPreferredCanvasFormat() { return 'bgra8unorm'; },
        },
        xr: {
          async isSessionSupported(mode) { return mode === 'immersive-vr'; },
          requestSession(mode, opts) {
            requestedCalls.push({ mode, opts });
            if (requestSessionImpl) return requestSessionImpl(mode, opts, session);
            return Promise.resolve(session);
          },
        },
      },
    });
    const runtime = new NSBrowserRuntime(makeCanvas());
    makeMemory(runtime);
    runtime.instance.exports.frame = () => {};
    return { runtime, session, requestedCalls, getNextCallback: () => nextXRCallback };
  };

  const makeViewerFrame = (getJointPose) => ({
    getViewerPose() {
      return {
        transform: { matrix: identityMat(0, 1.6, 0) },
        views: [{ eye: 'left', transform: { matrix: identityMat(0, 1.6, 0) }, projectionMatrix: proj01(0.1, 100) }],
      };
    },
    getPose() { return null; },
    ...(getJointPose !== undefined ? { getJointPose } : {}),
  });

  const perfDescriptor = Object.getOwnPropertyDescriptor(globalThis, 'performance');
  let nowMs = 1000;
  Object.defineProperty(globalThis, 'performance', {
    configurable: true,
    value: { now: () => nowMs },
  });

  try {
    // 3a. All 25 joints, joints 25..26 untracked, invalid indices, non-finite poses,
    //     snapshot freeze, 0.20s staleness expiry, removed anchors, immediate stop.
    {
      const { runtime, session, getNextCallback } = makeXRHarness();
      assert.equal(await runtime.initializeGPU(), true);
      assert.equal(runtime.viewImport('view_hands_snapshot', []), 0); // stopped when XR is supported but closed

      // Starting before entering session returns 0 (stopped) and promotes on open -> active.
      assert.equal(runtime.viewImport('view_hands_start', []), 0);
      assert.equal(runtime.viewImport('view_immersive_request', [1]), 1);
      assert.equal(runtime.viewImport('view_hands_snapshot', []), 1);
      assert.equal(runtime.viewImport('view_hands_start', []), 1); // idempotent while starting

      await new Promise(r => setTimeout(r, 10));
      assert.equal(runtime.viewImport('view_hands_snapshot', []), 2);
      assert.equal(runtime.viewImport('view_hands_start', []), 2); // idempotent while running
      assert.equal(runtime.viewImport('view_hand_tracked', [0]), 0);
      assert.equal(runtime.viewImport('view_hand_tracked', [1]), 0);

      const leftHand = makeMockHand('L');
      const rightHand = makeMockHand('R');
      session.inputSources = [
        { handedness: 'none', targetRayMode: 'gaze', hand: makeMockHand('N') },
        { handedness: 'right', targetRayMode: 'tracked-pointer' }, // controller without hand
        { handedness: 'left', targetRayMode: 'tracked-pointer', hand: leftHand },
        { handedness: 'right', targetRayMode: 'tracked-pointer', hand: rightHand },
        { handedness: 'left', targetRayMode: 'tracked-pointer', hand: new Map() }, // empty duplicate
      ];

      let poseShift = 0;
      let jointPoseCalls = 0;
      const getJointPose = (space) => {
        jointPoseCalls += 1;
        if (space.tag === 'L' && space.idx === 3) {
          return { transform: { position: { x: NaN, y: 1, z: -0.5 } } }; // non-finite rejected
        }
        if (space.tag === 'R' && space.idx === 12) {
          return { transform: { position: { x: 0.2, y: Infinity, z: -0.5 } } }; // non-finite rejected
        }
        if (space.tag === 'R' && space.idx === 13) {
          return null; // untracked joint
        }
        const side = space.tag === 'L' ? -1 : 1;
        return {
          transform: {
            position: {
              x: side * (0.1 + space.idx * 0.01) + poseShift,
              y: 1.0 + space.idx * 0.02,
              z: -0.3 - space.idx * 0.005,
            },
          },
        };
      };

      let frameChecks = null;
      runtime.instance.exports.frame = () => {
        if (frameChecks) frameChecks();
      };

      // Frame 1 at t = 1.000s
      nowMs = 1000;
      frameChecks = () => {
        assert.equal(runtime.viewImport('view_hands_snapshot', []), 2);
        const callsAfterFirstSnap = jointPoseCalls;
        // Changing pose source mid-frame and calling snapshot again stays frozen on the same XRFrame.
        poseShift = 9.0;
        assert.equal(runtime.viewImport('view_hands_snapshot', []), 2);
        assert.equal(jointPoseCalls, callsAfterFirstSnap);
        poseShift = 0;
      };
      getNextCallback()(16.6, makeViewerFrame(getJointPose));

      assert.equal(runtime.viewImport('view_hand_tracked', [0]), 1);
      assert.equal(runtime.viewImport('view_hand_tracked', [1]), 1);
      for (let j = 0; j < 25; j++) {
        if (j === 3) {
          assert.equal(runtime.viewImport('view_hand_joint_tracked', [0, j]), 0);
          assert.equal(runtime.viewImport('view_hand_joint_position', [0, j, 0]), 0);
        } else {
          assert.equal(runtime.viewImport('view_hand_joint_tracked', [0, j]), 1);
          assert.ok(Math.abs(runtime.viewImport('view_hand_joint_position', [0, j, 0]) - (-(0.1 + j * 0.01))) < 1e-9);
          assert.ok(Math.abs(runtime.viewImport('view_hand_joint_position', [0, j, 1]) - (1.0 + j * 0.02)) < 1e-9);
          assert.ok(Math.abs(runtime.viewImport('view_hand_joint_position', [0, j, 2]) - (-0.3 - j * 0.005)) < 1e-9);
        }
        if (j === 12 || j === 13) {
          assert.equal(runtime.viewImport('view_hand_joint_tracked', [1, j]), 0);
          assert.equal(runtime.viewImport('view_hand_joint_position', [1, j, 1]), 0);
        } else {
          assert.equal(runtime.viewImport('view_hand_joint_tracked', [1, j]), 1);
          assert.ok(Math.abs(runtime.viewImport('view_hand_joint_position', [1, j, 0]) - (0.1 + j * 0.01)) < 1e-9);
        }
      }
      // Joints 25 and 26 (visionOS forearm joints) stay untracked with zero positions.
      for (const forearm of [25, 26]) {
        for (const h of [0, 1]) {
          assert.equal(runtime.viewImport('view_hand_joint_tracked', [h, forearm]), 0);
          for (const axis of [0, 1, 2]) {
            assert.equal(runtime.viewImport('view_hand_joint_position', [h, forearm, axis]), 0);
          }
        }
      }
      // Invalid indices return 0.
      assert.equal(runtime.viewImport('view_hand_tracked', [-1]), 0);
      assert.equal(runtime.viewImport('view_hand_tracked', [2]), 0);
      assert.equal(runtime.viewImport('view_hand_tracked', [0.5]), 0);
      assert.equal(runtime.viewImport('view_hand_joint_tracked', [0, -1]), 0);
      assert.equal(runtime.viewImport('view_hand_joint_tracked', [0, 27]), 0);
      assert.equal(runtime.viewImport('view_hand_joint_tracked', [0, 1.5]), 0);
      assert.equal(runtime.viewImport('view_hand_joint_position', [0, 0, -1]), 0);
      assert.equal(runtime.viewImport('view_hand_joint_position', [0, 0, 3]), 0);
      assert.equal(runtime.viewImport('view_hand_joint_position', [0, 0, 0.5]), 0);

      // Frame 2 updates live sample without mutating previous frozen snapshot until snapshot() is called.
      poseShift = 2.0;
      nowMs = 1050;
      frameChecks = null;
      getNextCallback()(33.3, makeViewerFrame(getJointPose));
      assert.ok(Math.abs(runtime.viewImport('view_hand_joint_position', [0, 0, 0]) - (-0.1)) < 1e-9);
      assert.equal(runtime.viewImport('view_hands_snapshot', []), 2);
      assert.ok(Math.abs(runtime.viewImport('view_hand_joint_position', [0, 0, 0]) - 1.9) < 1e-9);

      // 0.20s staleness expiry: valid at +0.200s, expired at +0.201s.
      nowMs = 1250;
      assert.equal(runtime.viewImport('view_hands_snapshot', []), 2);
      assert.equal(runtime.viewImport('view_hand_tracked', [0]), 1);
      nowMs = 1251;
      assert.equal(runtime.viewImport('view_hands_snapshot', []), 2);
      assert.equal(runtime.viewImport('view_hand_tracked', [0]), 0);
      assert.equal(runtime.viewImport('view_hand_tracked', [1]), 0);
      assert.equal(runtime.viewImport('view_hand_joint_position', [0, 0, 0]), 0);

      // Removed anchor on next frame clears only the removed hand even within 0.20s.
      poseShift = 0;
      nowMs = 1300;
      getNextCallback()(50.0, makeViewerFrame(getJointPose));
      assert.equal(runtime.viewImport('view_hands_snapshot', []), 2);
      assert.equal(runtime.viewImport('view_hand_tracked', [0]), 1);
      assert.equal(runtime.viewImport('view_hand_tracked', [1]), 1);

      session.inputSources = [{ handedness: 'right', targetRayMode: 'tracked-pointer', hand: rightHand }];
      nowMs = 1320;
      getNextCallback()(66.6, makeViewerFrame(getJointPose));
      assert.equal(runtime.viewImport('view_hands_snapshot', []), 2);
      assert.equal(runtime.viewImport('view_hand_tracked', [0]), 0);
      assert.equal(runtime.viewImport('view_hand_joint_tracked', [0, 0]), 0);
      assert.equal(runtime.viewImport('view_hand_tracked', [1]), 1);

      // Immediate invalidation on view_hands_stop().
      runtime.viewImport('view_hands_stop', []);
      assert.equal(runtime.viewImport('view_hand_tracked', [1]), 0);
      assert.equal(runtime.viewImport('view_hand_joint_tracked', [1, 0]), 0);
      assert.equal(runtime.viewImport('view_hand_joint_position', [1, 0, 0]), 0);
      assert.equal(runtime.viewImport('view_hands_snapshot', []), 0);

      runtime.viewImport('view_immersive_request', [0]);
      await new Promise(r => setTimeout(r, 10));
    }

    // 3b. Session where 'hand-tracking' is NOT granted in enabledFeatures -> VIEW_HANDS_UNSUPPORTED (-2).
    {
      const { runtime, requestedCalls } = makeXRHarness({ enabledFeatures: ['local-floor', 'webgpu'] });
      assert.equal(await runtime.initializeGPU(), true);
      assert.equal(runtime.viewImport('view_immersive_request', [1]), 1);
      assert.equal(runtime.viewImport('view_hands_start', []), 1); // starting while session resolves
      await new Promise(r => setTimeout(r, 10));
      assert.ok(requestedCalls[0].opts.optionalFeatures.includes('hand-tracking'));
      assert.equal(runtime.viewImport('view_immersive_status', []), 2);
      assert.equal(runtime.viewImport('view_hands_snapshot', []), -2);
      assert.equal(runtime.viewImport('view_hands_start', []), -2);
      assert.equal(runtime.viewImport('view_hand_tracked', [0]), 0);
      runtime.viewImport('view_immersive_request', [0]);
      await new Promise(r => setTimeout(r, 10));
      // Exiting clears the session-specific unsupported state so a later session can try again.
      assert.equal(runtime.viewImport('view_hands_snapshot', []), 0);
    }

    // 3c. Fallback requestSession path (when requiredFeatures: ['webgpu'] hits NotSupportedError)
    //     still includes 'hand-tracking' in optionalFeatures.
    {
      const { runtime, requestedCalls } = makeXRHarness({
        requestSessionImpl(_mode, opts, session) {
          if (opts.requiredFeatures?.includes('webgpu')) {
            const err = new Error('webgpu feature unsupported');
            err.name = 'NotSupportedError';
            return Promise.reject(err);
          }
          return Promise.resolve(session);
        },
      });
      assert.equal(await runtime.initializeGPU(), true);
      assert.equal(runtime.viewImport('view_immersive_request', [1]), 1);
      await new Promise(r => setTimeout(r, 10));
      assert.equal(requestedCalls.length, 2);
      assert.ok(requestedCalls[0].opts.optionalFeatures.includes('hand-tracking'));
      assert.ok(requestedCalls[1].opts.optionalFeatures.includes('hand-tracking'));
      assert.equal(runtime.viewImport('view_immersive_status', []), 2);
      runtime.viewImport('view_immersive_request', [0]);
      await new Promise(r => setTimeout(r, 10));
    }

    // 3d. Stopping hands while session is opening prevents session activation from reviving them.
    {
      const { runtime } = makeXRHarness();
      assert.equal(await runtime.initializeGPU(), true);
      assert.equal(runtime.viewImport('view_immersive_request', [1]), 1);
      assert.equal(runtime.viewImport('view_hands_start', []), 1);
      runtime.viewImport('view_hands_stop', []);
      await new Promise(r => setTimeout(r, 10));
      assert.equal(runtime.viewImport('view_immersive_status', []), 2);
      assert.equal(runtime.viewImport('view_hands_snapshot', []), 0);
      runtime.viewImport('view_immersive_request', [0]);
      await new Promise(r => setTimeout(r, 10));
    }

    // 3e. Session failure while hands are starting transitions to VIEW_HANDS_FAILED (-1) until stop + retry.
    {
      let shouldFail = true;
      const { runtime } = makeXRHarness({
        requestSessionImpl(_mode, _opts, session) {
          return shouldFail ? Promise.reject(new Error('user denied')) : Promise.resolve(session);
        },
      });
      assert.equal(await runtime.initializeGPU(), true);
      const oldWarn = console.warn;
      console.warn = () => {};
      try {
        assert.equal(runtime.viewImport('view_immersive_request', [1]), 1);
        assert.equal(runtime.viewImport('view_hands_start', []), 1);
        await new Promise(r => setTimeout(r, 10));
      } finally {
        console.warn = oldWarn;
      }
      assert.equal(runtime.viewImport('view_immersive_status', []), -1);
      assert.equal(runtime.viewImport('view_hands_snapshot', []), -1);
      assert.equal(runtime.viewImport('view_hands_start', []), -1); // must stop before retry
      runtime.viewImport('view_hands_stop', []);
      assert.equal(runtime.viewImport('view_hands_snapshot', []), 0);
      shouldFail = false;
      assert.equal(runtime.viewImport('view_immersive_request', [1]), 1);
      assert.equal(runtime.viewImport('view_hands_start', []), 1);
      await new Promise(r => setTimeout(r, 10));
      assert.equal(runtime.viewImport('view_hands_snapshot', []), 2);
      runtime.viewImport('view_immersive_request', [0]);
      await new Promise(r => setTimeout(r, 10));
    }

    // 3f. Active session lacking frame.getJointPose reports VIEW_HANDS_UNSUPPORTED (-2).
    {
      const { runtime, getNextCallback } = makeXRHarness({ enabledFeatures: undefined });
      assert.equal(await runtime.initializeGPU(), true);
      assert.equal(runtime.viewImport('view_immersive_request', [1]), 1);
      await new Promise(r => setTimeout(r, 10));
      assert.equal(runtime.viewImport('view_hands_start', []), 2);
      getNextCallback()(16.6, makeViewerFrame(undefined));
      assert.equal(runtime.viewImport('view_hands_snapshot', []), -2);
      assert.equal(runtime.viewImport('view_hands_start', []), -2);
      runtime.viewImport('view_immersive_request', [0]);
      await new Promise(r => setTimeout(r, 10));
    }
  } finally {
    if (perfDescriptor) Object.defineProperty(globalThis, 'performance', perfDescriptor);
  }
}

// 4. xrWebGPUOnly ignores XRWebGLLayer when XRGPUBinding is absent.
{
  const prevBinding = globalThis.XRGPUBinding;
  const prevGL = globalThis.XRWebGLLayer;
  const prevNav = Object.getOwnPropertyDescriptor(globalThis, 'navigator');
  try {
    delete globalThis.XRGPUBinding;
    globalThis.XRWebGLLayer = class MockGL {};
    const { device } = makeDevice();
    Object.defineProperty(globalThis, 'navigator', {
      configurable: true,
      value: {
        gpu: {
          async requestAdapter() { return { async requestDevice() { return device; } }; },
          getPreferredCanvasFormat() { return 'bgra8unorm'; },
        },
        xr: { async isSessionSupported() { return true; }, async requestSession() { throw new Error('must not be called'); } },
      },
    });
    const rt = new NSBrowserRuntime(makeCanvas());
    rt.xrWebGPUOnly = true;
    makeMemory(rt);
    assert.equal(await rt.initializeGPU(), true);
    assert.equal(rt.hasXRBindingSupport(), false);
    assert.equal(rt.viewImport('view_immersive_supported', []), 0);
    assert.equal(rt.viewImport('view_immersive_request', [1]), 0);
  } finally {
    if (prevBinding !== undefined) globalThis.XRGPUBinding = prevBinding; else delete globalThis.XRGPUBinding;
    if (prevGL !== undefined) globalThis.XRWebGLLayer = prevGL; else delete globalThis.XRWebGLLayer;
    Object.defineProperty(globalThis, 'navigator', prevNav);
  }
}
