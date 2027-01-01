/// Own reporting hooks, draw identities and pending samples for the active page scenario.
let integrationState;
/// Allocate distinct dataset owners across reporting resets.
let integrationOwnerSequence = 0;
/// Hold pending input and callbacks until browser driving stops.
let integrationDriver;

/// Enable input driving or restore temporary overrides and invalidate outstanding actions.
export function mmltkIntegrationDriver(enabled) {
  if (!enabled) {
    integrationState?.statusPending?.('invalidated');
    restoreStatusFixture(integrationState);
    mmltkIntegrationRestoreCanvasSize();
    mmltkIntegrationCancelNumberEdit();
    integrationDriver?.keyboardCompletion?.(false);
    const retired = integrationDriver;
    integrationDriver = undefined;
    const pending = integrationState?.fpsPending;
    if (integrationState) {
      integrationState.fpsPending = undefined;
      integrationState.compositionPending = undefined;
      integrationState.boundaryPending = undefined;
      integrationState.boundaryLatest = undefined;
    }
    if (retired) {
      delete window.mmltkIntegrationWithheld;
      retired.withheld?.finish();
    }
    for (const complete of retired?.completions ?? []) complete('invalidated');
    pending?.completed('failed');
    return;
  }
  if (integrationDriver) return;
  const driver = integrationDriver = {integrationFullscreenSettled:false, integrationAnnotationPointerEnd:null,
    pendingSurfaceClick:undefined, readySurface:undefined, completions:undefined};
  /// Start, inspect or finish one page-owned observation from serialized inspector input.
  window.mmltkIntegrationWithheld = (operation, encoded, collectCopies = false) => {
    if (integrationDriver !== driver) return false;
    if (operation === 'start') {
      if (driver.withheld) throw Error('A withheld source observation is already active');
      // The inspector compartment is destroyed after this call. Its only input
      // is text; parse it here so every retained object lives in the page.
      driver.withheld = observeWithheldSources(JSON.parse(encoded), collectCopies);
      return true;
    }
    if (!driver.withheld) throw Error('No active withheld source observation');
    if (operation === 'read') return driver.withheld.read();
    if (operation !== 'finish') throw Error('Unknown withheld source observation operation');
    const observation = driver.withheld;
    driver.withheld = undefined;
    return observation.finish();
  };
}

/// Install reporting listeners once or remove them and settle pending observations.
export function mmltkIntegrationInitialize(enabled) {
  if (!enabled) {
    if (integrationState) {
      restoreStatusFixture(integrationState);
      integrationState.datasetPixels?.finish('invalidated');
      for (const type of integrationState.inputTypes) {
        window.removeEventListener(type, integrationState.onInput, true);
      }
      const retired = integrationState;
      integrationState = undefined;
      delete window.mmltkIntegrationRecovery;
      delete window.mmltkIntegrationWindowTrace;
      for (const complete of retired.completions) complete('invalidated', 0, 0);
    }
    return;
  }
  if (integrationState) return;
  integrationState = {
    datasetOwner: ++integrationOwnerSequence,
    datasetPixelReports: 0,
    integrationSurfaceDraws: new Map(),
    completions: new Set(),
    initialAtlasExpected: false,
    initialAtlasWithoutInput: false,
    initialAtlasInputCount: 0,
    initialAtlasCompleted: false,
    boundaryPending: undefined,
    boundaryLatest: undefined,
    compositionPending: undefined,
    canvasScratch: undefined,
    canvasContext: undefined,
    primaryActions: new Map(),
    primarySequence: 0,
    primaryInput: 0,
    statusInput: 0,
    primaryPage: undefined,
    primaryScale: 1,
    fpsDraw: undefined,
    fpsPending: undefined,
    integrationRenderKey: 0,
    inputTypes: ['pointermove', 'pointerdown', 'pointerup', 'wheel', 'focus', 'keydown', 'resize'],
    onInput: undefined,
  };
  const owner = integrationState;
  /// Remember the latest window transition, successful presentation and root measurement.
  window.mmltkIntegrationWindowTrace = record => {
    if (integrationState !== owner) return;
    owner.windowTransition = record;
    if (record.event === "iced.window.presented") owner.windowDraw = record;
    if (record.event === "iced.window.root") owner.windowRoot = record;
  };
  /// Report recovery overlay and reload visibility with the failure detail.
  window.mmltkIntegrationRecovery = (message, manual) => {
    if (integrationState !== owner) return;
    const overlay = document.getElementById('mmltk-recovery');
    const button = document.getElementById('mmltk-recovery-button');
    report({event: 'integration.graphics.recovery', detail: message, manual,
      visible: !!overlay && !overlay.hidden && getComputedStyle(overlay).display !== 'none',
      reload: !!button && !button.hidden && getComputedStyle(button).display !== 'none'});
  };
  /// Track intervening input and flag gestures during the first unattended gallery completion.
  integrationState.onInput = (event) => {
    if (integrationState !== owner) return;
    ++owner.statusInput;
    if (owner.compileResize && ['pointermove', 'pointerdown', 'pointerup', 'wheel', 'keydown'].includes(event.type)) {
      ++owner.compileResize.inputs;
    }
    if (event.type !== 'pointermove' || event.buttons) ++owner.primaryInput;
    if (!integrationState.initialAtlasWithoutInput || event.type === 'resize') return;
    integrationState.initialAtlasInputCount++;
    report({event: 'integration.failure', control: 'explore.gallery.workspace',
      detail: `input during initial atlas completion: ${event.type}`,
      a: String(integrationState.initialAtlasInputCount), b: '0', c: '0', d: '0'});
  };
  for (const type of integrationState.inputTypes) {
    window.addEventListener(type, integrationState.onInput, true);
  }
}

/// Observe up to eight requested sources during bounded control holds, optionally retaining
/// submitted copies. Begin a hold only after a real write and require the new pixels in a submitted
/// canvas draw.
function observeWithheldSources(expected, collectCopies) {
  if (!Array.isArray(expected) || (!expected.length && !collectCopies) || expected.length > 8 ||
      !expected.every(item => typeof item.kind === 'string' && typeof item.control === 'string')) {
    throw Error('Invalid expected workspace sources');
  }
  const result = {device_pixel_ratio: window.devicePixelRatio, frames: []};
  const undo = [], completed = new Set();
  const copies = collectCopies ? new Map() : undefined;
  let evicted = 0;
  let current, restoreReceiver, held, lastGallery, withdrawal, withdrawalFrame, retirement, timer;
  let stopped = false, replaying = false, overflow = false;
  /// Record only the first instrumentation failure for the inspector.
  const error = reason => { result.instrumentation_error ??= String(reason); };
  /// End the hold, replay writes in order and drain incoming records separately.
  function release() {
    clearTimeout(timer);
    const prior = held;
    held = undefined;
    if (!prior) return;
    replaying = true;
    const incoming = [];
    for (const entry of prior.calls) {
      if (entry.incoming) incoming.push(entry.call);
      else { try { entry.call(); } catch (e) { error(e); } }
    }
    // Writes retain their original FIFO order. Deliver received records one at
    // a time so the Wasm receiver can drain between callbacks, as it can between
    // ordinary WebSocket events. Finish/reset may restore the hooks immediately;
    // this microtask chain owns the remaining callbacks until delivery completes.
    let next = 0;
    /// Deliver one buffered record per microtask so Wasm can drain between callbacks.
    function receive() {
      if (next === incoming.length) { replaying = false; return; }
      try { incoming[next++](); } catch (e) { error(e); }
      queueMicrotask(receive);
    }
    queueMicrotask(receive);
  }
  /// Release the observed hold after submission unless another hold replaced it.
  function releaseAfterSubmission() {
    const recorded = held;
    queueMicrotask(() => { if (held === recorded) release(); });
  }
  /// Buffer at most 512 calls and 16 MiB before releasing on overflow.
  function queue(call, bytes, incoming = false) {
    if (held.calls.length >= 512 || (held.bytes += bytes) > 16 * 1024 * 1024) {
      overflow = true;
      release();
      call();
    } else held.calls.push({call, incoming});
  }
  /// Attach only to an open application socket with an installed message receiver.
  function attach(socket) {
    if (!(socket instanceof WebSocket) || socket === current || socket.readyState !== WebSocket.OPEN || typeof socket.onmessage !== 'function') return;
    const url = new URL(socket.url);
    if (url.host !== window.location.host || url.pathname !== '/mmltk' || !url.searchParams.has('session')) return;
    if (held && held.socket !== socket) release();
    restoreReceiver?.();
    current = socket;
    const receive = socket.onmessage;
    /// Delay incoming records during a hold and skip replay after receiver retirement.
    const wrapped = function(event) {
      if (held?.socket === this) {
        queue(() => {
          // Socket retirement removes the callback before dropping its Wasm
          // closure. A held event has the same handler lifetime as an ordinary
          // event, including retirement while earlier records are replayed.
          if (this.onmessage === wrapped || this.onmessage === receive) {
            Reflect.apply(receive, this, [event]);
          }
        }, event.data.byteLength, true);
        return;
      }
      return Reflect.apply(receive, this, [event]);
    };
    socket.onmessage = wrapped;
    /// Restore the previous message callback only if this wrapper still owns it.
    restoreReceiver = () => { if (socket.onmessage === wrapped) socket.onmessage = receive; };
  }
  /// Start timing a hold on the current socket with empty offer and call queues.
  function begin() {
    held = {socket: current, start: performance.now(), offers: new Map(), calls: [], bytes: 0};
  }
  /// Hold incoming records for up to four seconds while checking for an empty canvas after gallery
  /// withdrawal.
  function expectWithdrawal() {
    if (!expected.some(item => item.control === 'explore.gallery.workspace')) return;
    release();
    if (!lastGallery || current?.readyState !== WebSocket.OPEN) {
      error('No submitted Explore gallery or active control socket before Stop');
      return;
    }
    begin();
    withdrawal = lastGallery;
    timer = setTimeout(() => {
      error('No empty canvas after authoritative FD withdrawal with control callbacks held');
      withdrawal = withdrawalFrame = undefined;
      release();
    }, 4000);
  }
  /// Record a trusted withdrawal covering the last submitted gallery source.
  function withdrawn(event) {
    if (!withdrawal || !event.isTrusted) return;
    const [arena, source, instance, through] = event.detail.split(':');
    if (source === withdrawal.kind && BigInt(through) >= BigInt(withdrawal.source)) {
      withdrawalFrame = {arena, source, instance, through, after: performance.now()};
    }
  }
  /// Track the trusted retirement request for the observed gallery arena.
  function retiring(event) {
    const prior = withdrawal ?? result.withdrawal?.prior;
    if (!event.isTrusted || !prior || event.detail !== prior.arena) return;
    // The dispatcher has requested physical retirement of the destination.
    // Existing encoder reads settle independently of this observation.
    retirement = {arena: event.detail, after: performance.now()};
    if (result.withdrawal) result.withdrawal.retirement = retirement;
  }
  /// Release pending traffic, remove hooks once and return accumulated submission evidence.
  function finish() {
    if (!stopped) {
      stopped = true;
      release();
      for (const restore of undo.reverse()) {
        try { restore(); } catch (e) { error(e); }
      }
      restoreReceiver?.();
      current = restoreReceiver = undefined;
    }
    return copies ? {...result, overflow, submitted_copies: [...copies.values()], evicted} : {...result, overflow};
  }
  try {
    window.addEventListener('pagehide', finish, true);
    undo.push(() => window.removeEventListener('pagehide', finish, true));
    if (expected.length) {
      const send = Object.getOwnPropertyDescriptor(WebSocket.prototype, 'send');
      const data = Object.getOwnPropertyDescriptor(MessageEvent.prototype, 'data');
      /// Observe the receiving socket while preserving the original event data accessor.
      Object.defineProperty(MessageEvent.prototype, 'data', {...data, get() {
        attach(this.currentTarget);
        return Reflect.apply(data.get, this, []);
      }});
      undo.push(() => Object.defineProperty(MessageEvent.prototype, 'data', data));
      /// Hold traffic for up to 250 milliseconds after a real write and copy deferred binary payloads
      /// before Wasm reuses them.
      Object.defineProperty(WebSocket.prototype, 'send', {...send, value: function(...args) {
        attach(this);
        if (held?.socket === this && !withdrawal) {
          // WebSocket normally copies synchronously; a delayed call must own
          // bytes independently of the caller's reused or grown Wasm memory.
          const payload = args[0];
          args[0] = ArrayBuffer.isView(payload)
            ? new Uint8Array(payload.buffer, payload.byteOffset, payload.byteLength).slice()
            : payload instanceof ArrayBuffer ? payload.slice(0) : payload;
          queue(() => Reflect.apply(send.value, this, args), args[0].byteLength);
          return;
        }
        const returned = Reflect.apply(send.value, this, args);
        if (!stopped && !replaying && !held && completed.size < expected.length &&
            current === this && this.readyState === WebSocket.OPEN) {
          begin();
          timer = setTimeout(release, 250);
        }
        return returned;
      }});
      undo.push(() => Object.defineProperty(WebSocket.prototype, 'send', send));
      window.addEventListener('gpuexternaltexturewithdrawn', withdrawn, true);
      undo.push(() => window.removeEventListener('gpuexternaltexturewithdrawn', withdrawn, true));
      window.addEventListener('gpuexternaltextureretiring', retiring, true);
      undo.push(() => window.removeEventListener('gpuexternaltextureretiring', retiring, true));
    }
    window.mmltkInspector.observeWorkspace(null, undo, result, () => {}, {
      /// Timestamp up to 32 recent publication offers for outstanding source kinds.
      offer(fd) {
        if (!held || !expected.some((entry, index) => entry.kind === fd.kind && !completed.has(index))) return;
        if (held.offers.size >= 32) held.offers.delete(held.offers.keys().next().value);
        held.offers.set(fd.publication, performance.now());
      },
      /// Record the first qualifying submitted canvas without image draws after withdrawal.
      canvas(frame) {
        if (!withdrawalFrame || !held || !frame.pass_records.some(pass => pass.canvas_target?.texture === frame.canvas_texture_at_submit) ||
            frame.pass_records.some(pass => pass.image_draws && pass.canvas_target?.texture === frame.canvas_texture_at_submit)) return;
        result.withdrawal = {prior: withdrawal, fd: withdrawalFrame, retirement, empty: frame, blocked_records: held.calls.length};
        withdrawal = withdrawalFrame = undefined;
        releaseAfterSubmission();
      },
      /// Match verified canvas draws to held offers and optionally retain 256 distinct submitted copies.
      submitted(frame, product, passIndex, drawIndex) {
        const pass = frame.pass_records[passIndex];
        if (!frame.submission || !product.fd_verified || !pass?.canvas_target ||
            pass.canvas_target.texture !== frame.canvas_texture_at_submit || pass.products[drawIndex] !== product) return;
        // Pass metadata is shared across this buffer's callbacks. The coordinates
        // select this draw after later callbacks finish populating the same passes.
        const selected_draw = [passIndex, drawIndex];
        if (copies) {
          const key = product.arena + ':' + product.publication;
          if (!copies.has(key)) {
            if (copies.size === 256) { copies.delete(copies.keys().next().value); ++evicted; }
            copies.set(key, {...frame, selected_draw});
          }
        }
        if (expected.length && product.control === 'explore.gallery.workspace') lastGallery = {...product};
        if (!held || withdrawal) return;
        const index = expected.findIndex((entry, i) => !completed.has(i) && entry.kind === product.kind &&
          (!entry.control || entry.control === product.control));
        const offered = held.offers.get(product.publication);
        if (index < 0 || offered === undefined) return;
        result.frames.push({...frame, selected_draw, expected_index: index, withheld_at: held.start,
          offered_at: offered, blocked_records: held.calls.length});
        completed.add(index);
        releaseAfterSubmission();
      }
    });
    /// Report completion count, current hold state and buffer overflow without removing
    /// instrumentation.
    return {expectWithdrawal, finish, read: () => ({completed: completed.size, holding: !!held, overflow})};
  } catch (e) {
    finish();
    throw e;
  }
}
/// Arm withdrawal evidence on the current inspector observation if installed.
export function mmltkIntegrationExpectExploreWithdrawal() {
  integrationDriver?.withheld?.expectWithdrawal();
}
/// Mark the first gallery submission for an input-free completion check.
export function mmltkIntegrationExpectInitialAtlas() {
  if (integrationState && !integrationState.initialAtlasCompleted) integrationState.initialAtlasExpected = true;
}

// Every asynchronous entry captures its scheduling owner. Reset settles all
// once callbacks while their bindgen storage is still alive; queued work then
// becomes inert, including nested frames and finally blocks.
/// Run an animation callback only while its scheduling driver is current.
function integrationFrame(callback) {
  const owner = integrationDriver;
  if (owner) requestAnimationFrame(() => {
    if (integrationDriver === owner) callback();
  });
}
/// Queue a microtask that becomes inert if the browser driver is replaced.
function integrationMicrotask(callback) {
  const owner = integrationDriver;
  if (owner) queueMicrotask(() => {
    if (integrationDriver === owner) callback();
  });
}
/// Register a single-use completion or invalidate it immediately if its owner is absent.
function integrationCompletion(callback, owner = integrationState, scheduler) {
  let pending = true;
  /// Unregister from both owners before delivering the first completion.
  const complete = (outcome, first = 0, second = 0) => {
    if (!pending) return;
    pending = false;
    owner?.completions?.delete(complete);
    scheduler?.completions?.delete(complete);
    callback(outcome, first, second);
  };
  if (owner) {
    (owner.completions ??= new Set()).add(complete);
    if (scheduler) (scheduler.completions ??= new Set()).add(complete);
  } else complete('invalidated', 0, 0);
  return complete;
}
/// Retire pending work and recreate previously enabled reporting and input owners.
export function mmltkIntegrationResetScenario() {
  const enabled = !!integrationState, driver = !!integrationDriver;
  mmltkIntegrationInitialize(false);
  mmltkIntegrationDriver(false);
  mmltkIntegrationDriver(driver);
  mmltkIntegrationInitialize(enabled);
}
/// Capture canvas identity, backing size and CSS position and dimensions.
function canvasGeometry() {
  const canvas = document.querySelector('canvas'), css = canvas?.getBoundingClientRect();
  return {canvas, width: canvas?.width, height: canvas?.height,
    css: css && [css.x, css.y, css.width, css.height]};
}
/// Require the same canvas element and exact CSS and backing geometry.
function sameGeometry(left, right) {
  return !!left.canvas && left.canvas === right.canvas && left.width === right.width &&
    left.height === right.height && left.css.every((value, index) => value === right.css[index]);
}
/// Accept unsigned 64-bit bigints or nonnegative safe JavaScript integers.
function isU64Revision(value) {
  return typeof value === 'bigint' ? value >= 0n && value <= 0xffffffffffffffffn :
    Number.isSafeInteger(value) && value >= 0;
}
/// Match the source and presentation revisions without lossy number conversion.
function matchesFrame(drawn, source, presentation) {
  return !!drawn && drawn.sourceRevision === BigInt(source) &&
    drawn.presentationRevision === BigInt(presentation);
}
/// Reuse the last draw while its key and canvas geometry match, updating the presentation baseline.
export function mmltkIntegrationReceipt(control, key, sourceRevision, presentationRevision) {
  if (!integrationState) return;
  const previous = integrationState.integrationSurfaceDraws.get(control), geometry = canvasGeometry();
  if (previous?.key !== key || !sameGeometry(previous.geometry, geometry)) {
    integrationState.integrationSurfaceDraws.set(control, {key,
      sourceRevision: BigInt(sourceRevision), presentationRevision: BigInt(presentationRevision), geometry});
  }
  integrationState.integrationSurfaceDraws.get(control).beforePresent = integrationState.windowDraw;
}

/// Sample an already presented live draw in a microtask or wait for the next frame. Read before the
/// next callback can replace the canvas.
function sampleLiveDraw(receipt, sample) {
  const draw = receipt.owner.windowDraw;
  if (draw && draw !== receipt.drawn.beforePresent) integrationMicrotask(sample);
  else integrationFrame(sample);
}

/// Borrow the current reporting owner and draw record for a named control.
export function mmltkIntegrationProbe(control) {
  if (!integrationState) return undefined;
  return {owner: integrationState, control, drawn: integrationState?.integrationSurfaceDraws.get(control)};
}
/// Check that reporting, draw identity and canvas geometry still match the receipt.
function probeCurrent(receipt) {
  return !!receipt?.owner && !!receipt.drawn && integrationState === receipt.owner &&
    integrationState.integrationSurfaceDraws.get(receipt.control) === receipt.drawn &&
    sameGeometry(receipt.drawn.geometry, canvasGeometry());
}

/// Return the matching canvas or signal invalidation on stale geometry or identity. Check the full
/// identity including both native revisions and empty image names.
function probeCanvas(receipt, completed, identity) {
  if (probeCurrent(receipt) && (!identity || (Object.hasOwn(identity, 'key')
      ? receipt.drawn.key === identity.key
      : receipt.control === identity.control && matchesFrame(receipt.drawn, identity.source, identity.presentation)))) {
    return receipt.drawn.geometry.canvas;
  }
  completed?.('invalidated');
}

/// Validate a draw before scheduling readback and supply a repeatable freshness check.
function admitProbe(receipt, callback, identity, deferred = true) {
  const owner = integrationState;
  const driver = deferred ? integrationDriver : undefined;
  const completed = integrationCompletion(callback, owner, driver);
  if (!owner) return;
  /// Revalidate driver ownership and the requested draw immediately before sampling.
  const sample = () => {
    if (deferred && (!driver || integrationDriver !== driver)) { completed('invalidated'); return; }
    return probeCanvas(receipt, completed, identity);
  };
  const canvas = sample();
  if (canvas) return {canvas, sample, completed, drawn: receipt.drawn};
}

/// Build a primary mouse pointer event from canvas-relative CSS coordinates.
function integrationPointer(rect, x, y, type, buttons) {
  const event = new PointerEvent(type, {
    bubbles: true,
    cancelable: true,
    composed: true,
    clientX: rect.left + x,
    clientY: rect.top + y,
    pointerId: 1,
    pointerType: 'mouse',
    isPrimary: true,
    button: type === 'pointerdown' || type === 'pointerup' ? 0 : -1,
    buttons,
  });
  Object.defineProperties(event, {
    offsetX: {value: x},
    offsetY: {value: y},
    /// Expose the synthetic pointer as its sole coalesced sample.
    getCoalescedEvents: {value: () => [event]},
  });
  return event;
}

/// Require the target control and an exact or explicitly permitted newer source.
function matchesIntegrationSurfaceClick(pending, drawn) {
  return pending && drawn && pending.control === drawn.control &&
    (pending.allowNewer ? drawn.sourceRevision >= pending.sourceRevision :
      drawn.sourceRevision === pending.sourceRevision);
}

/// Dispatch one queued gesture only if both the request and draw survive the microtask.
function dispatchIntegrationSurfaceClick() {
  const owner = integrationDriver;
  const pending = owner?.pendingSurfaceClick, drawn = owner?.readySurface;
  if (!matchesIntegrationSurfaceClick(pending, drawn) || pending.queuedDraw === drawn) return;
  pending.queuedDraw = drawn;
  integrationMicrotask(() => {
    if (owner.pendingSurfaceClick !== pending || owner.readySurface !== drawn) return;
    owner.pendingSurfaceClick = undefined;
    const canvas = document.querySelector('canvas');
    if (!canvas) return;
    if (integrationState) report({
      event: pending.hover ? 'integration.surface_hover_dispatched' : 'integration.surface_click_dispatched',
      control: pending.control,
      detail: 'real-canvas-pointer',
      a: String(drawn.sourceRevision),
      b: String(drawn.presentationRevision),
      c: String(pending.x),
      d: String(pending.y),
    });
    if (pending.hover) canvas.dispatchEvent(integrationPointer(canvas.getBoundingClientRect(), pending.x, pending.y, 'pointermove', 0));
    else integrationClick(canvas, canvas.getBoundingClientRect(), pending.x, pending.y);
  });
}

/// Accept valid revision pairs and retry pointer delivery against the latest draw.
export function mmltkIntegrationDriverDraw(control, sourceRevision, presentationRevision) {
  const owner = integrationDriver;
  if (!owner || !isU64Revision(sourceRevision) || !isU64Revision(presentationRevision)) return;
  const previous = owner.readySurface;
  if (previous?.control !== control || !matchesFrame(previous, sourceRevision, presentationRevision)) {
    owner.readySurface = {control, sourceRevision: BigInt(sourceRevision), presentationRevision: BigInt(presentationRevision)};
  }
  dispatchIntegrationSurfaceClick();
}

/// Emit timestamped JSON while preserving exact identity digits and tracking unattended gallery
/// completion.
function report(record, fields = '{}') {
  if (!integrationState) return;
  record.elapsed_ms = performance.now();
  if (integrationState.initialAtlasExpected && !integrationState.initialAtlasCompleted
      && record.event === 'integration.explore_open_submission' && record.detail === 'submitted') {
    integrationState.initialAtlasWithoutInput = true;
    integrationState.initialAtlasInputCount = 0;
  } else if (record.event === 'integration.initial_atlas_complete') {
    integrationState.initialAtlasWithoutInput = false;
    integrationState.initialAtlasCompleted = true;
  }
  // Keep exact decimal identity fields out of JSON.parse and its Number conversion.
  const identity = fields.trim().slice(1, -1).trim();
  const encoded = JSON.stringify(record);
  const line = identity ? `{${identity},${encoded.slice(1)}` : encoded;
  if (typeof globalThis.dump === 'function') globalThis.dump(`${line}\n`);
  else console.error(line);
}

/// Forward four diagnostic values as strings while reporting is active.
export function mmltkIntegrationReport(event, control, detail, a, b, c, d) {
  if (!integrationState) return;
  report({event, control, detail, a: String(a), b: String(b), c: String(c), d: String(d)});
}

/// Find one of nine patches up to eight pixels square with at least half its pixels visibly lit,
/// optionally requiring color. Color checks reject neutral backgrounds and placeholders.
function sampleReadyCard(context, rectangle, chromatic = false) {
  const left = Math.ceil(rectangle[0]), top = Math.ceil(rectangle[1]);
  const spanX = Math.floor(rectangle[0] + rectangle[2]) - left;
  const spanY = Math.floor(rectangle[1] + rectangle[3]) - top;
  const width = Math.min(8, spanX), height = Math.min(8, spanY);
  if (width < 1 || height < 1) throw new Error('empty visible ready-cell interior');
  let x, y, pixels;
  let colored = 0;
  // A clipped or augmented image can have black padding at its center.
  // Search a bounded set of patches inside the actual visible interior,
  // retaining the selected physical coordinates for native pixel audit.
  for (const vertical of [.5, .9, .1]) {
    for (const horizontal of [.5, .9, .1]) {
      x = left + Math.round((spanX - width) * horizontal);
      y = top + Math.round((spanY - height) * vertical);
      pixels = context.getImageData(x, y, width, height).data;
      colored = 0;
      for (let p = 0; p < pixels.length; p += 4) {
        if (pixels[p + 3] > 0 && Math.max(pixels[p], pixels[p + 1], pixels[p + 2]) > 8
            && (!chromatic || Math.max(pixels[p], pixels[p + 1], pixels[p + 2]) - Math.min(pixels[p], pixels[p + 1], pixels[p + 2]) > 24)) {
          colored++;
        }
      }
      if (colored * 2 >= width * height) break;
    }
    if (colored * 2 >= width * height) break;
  }
  const matched = colored * 2 >= width * height;
  return {x, y, width, height, pixels, colored, matched};
}

/// Count nonblack ready gallery patches after presentation without injecting redraws or input.
export function mmltkIntegrationAtlasPixels(receipt, rectangles, cards, fields, sourceRevision, presentationRevision, callback) {
  const probe = admitProbe(receipt, callback, {control:'explore.gallery.workspace', source:sourceRevision, presentation:presentationRevision});
  if (!probe) return;
  const {completed} = probe;
  rectangles = rectangles.slice();
  cards = Array.from(cards);
  // The draw report is emitted while encoding Iced's current submission.
  // Sample the actual canvas at its next presentation opportunity, without
  // dispatching input, scheduling an Iced redraw, or introducing a timer.
  integrationFrame(() => {
    try {
      const canvas = probe.sample();
      if (!canvas) return;
      if (integrationState.initialAtlasInputCount !== 0) { completed('failed'); return; }
      const context = canvasSnapshot(canvas);
      const identity = JSON.parse(fields);
      if (cards.length * 4 !== rectangles.length) throw new Error('ready-cell identity count');
      let nonblack = 0;
      for (let i = 0; i < rectangles.length; i += 4) {
        const {x, y, width, height, pixels, colored, matched} =
          sampleReadyCard(context, rectangles.slice(i, i + 4));
        nonblack += Number(matched);
        const center = (Math.floor(height / 2) * width + Math.floor(width / 2)) * 4;
        const rgba = (pixels[center] | pixels[center + 1] << 8 | pixels[center + 2] << 16 | pixels[center + 3] << 24) >>> 0;
        const side = identity.image?.[2] / identity.columns;
        const sample = Number.isFinite(side) && side > 0 && identity.preview_size > 0 ? {
          cell_sample_x: Math.round((((x + Math.floor(width / 2) + .5 - identity.image[0]) % side) - identity.preview_x) / identity.preview_size * identity.card_extent * 1000),
          cell_sample_y: Math.round((((y + Math.floor(height / 2) + .5 - identity.image[1]) % side) - identity.preview_y) / identity.preview_size * identity.card_extent * 1000),
          cell_sample_rgba: rgba,
        } : {};
        report({event: 'integration.atlas_ready_cell', ...sample,
          compiled_index: cards[i / 4], canvas_x: x, canvas_y: y,
          sampled_pixels: width * height, colored_pixels: colored, matched}, fields);
      }
      report({event: 'integration.atlas_canvas_sample', control: 'explore.gallery.workspace',
        detail: 'javascript-pixel-counts', a: String(sourceRevision), b: String(presentationRevision),
        c: String(rectangles.length / 4), d: String(nonblack)});
      completed('observed', rectangles.length / 4, nonblack);
    } catch (error) {
      report({event: 'integration.failure', control: 'explore.gallery.workspace',
        detail: `initial atlas canvas read: ${error}`, a: '0', b: '0', c: '0', d: '0'});
      completed('failed');
    }
  });
}

/// Copy the WebGPU canvas once into reusable readback storage for a sample batch.
function canvasSnapshot(canvas) {
  if (!integrationState.canvasScratch || integrationState.canvasScratch.width !== canvas.width || integrationState.canvasScratch.height !== canvas.height) {
    integrationState.canvasScratch = new OffscreenCanvas(canvas.width, canvas.height);
    integrationState.canvasContext = integrationState.canvasScratch.getContext('2d', {willReadFrequently:true});
  }
  if (!integrationState.canvasContext) throw new Error('missing diagnostic canvas pixel reader');
  // Read the WebGPU canvas once per probe. Sampling that retained snapshot
  // avoids another GPU readback for every individual pixel in the batch.
  integrationState.canvasContext.clearRect(0, 0, canvas.width, canvas.height);
  integrationState.canvasContext.drawImage(canvas, 0, 0);
  return integrationState.canvasContext;
}

/// Compare composited card and grid pixels within four units per RGBA channel.
export function mmltkIntegrationAtlasComposition(receipt, points, cards, fields, source, presentation, columns, callback) {
  const probe = admitProbe(receipt, callback, {control:'explore.gallery.workspace', source, presentation});
  if (!probe) return;
  const {completed} = probe;
  if (integrationState.compositionPending?.drawn === receipt.drawn) { completed('invalidated'); return; }
  integrationState.compositionPending = probe;
  points = points.slice();
  cards = Array.from(cards);
  integrationFrame(() => {
    let matched = 0;
    let emitted = 0;
    try {
      const canvas = probe.sample();
      if (!canvas) return;
      const context = canvasSnapshot(canvas);
      for (let i = 0; i < points.length; i += 10) {
        const [x,y,screenX,screenY,r,g,b,a,kind,card] = points.slice(i,i+10);
        const observed = Array.from(context.getImageData(Math.floor(screenX),Math.floor(screenY),1,1).data);
        const expected = [r,g,b,a];
        const valid = observed.every((value,index)=>Math.abs(value-expected[index])<=4);
        matched += Number(valid);
        emitted += Number(kind !== 4);
        report({event:kind === 4 ? 'integration.atlas_grid_pixel' : 'integration.atlas_composition',columns,card,kind,
          sample_x:x,sample_y:y,canvas_x:screenX,canvas_y:screenY,expected,observed,
          matched:valid}, fields);
      }
      report({event:'integration.atlas_composition_complete',columns,cards,emitted}, fields);
      completed('observed', points.length/10,matched);
    } catch (error) {
      report({event:'integration.failure', detail:`atlas composition read: ${error}`});
      completed('failed');
    } finally {
      if (integrationState === receipt.owner && integrationState.compositionPending === probe) integrationState.compositionPending = undefined;
    }
  });
}
/// Queue a matching boundary sample, keeping only the newest waiting request.
export function mmltkIntegrationBoundaryPixels(points, fields, control, source, presentation) {
  if (!integrationState || !integrationDriver) return;
  const receipt = mmltkIntegrationProbe(control);
  if (!probeCanvas(receipt, undefined, {control, source, presentation})) return;
  const request = {points:points.slice(),fields,control,source,presentation,receipt};
  if (integrationState.boundaryPending) { integrationState.boundaryLatest = request; return; }
  runBoundaryPixels(request);
}
/// Read packed RGBA boundary values on the next frame and service the latest queued batch.
function runBoundaryPixels(request) {
  const {points,fields,control,receipt} = request;
  integrationState.boundaryPending = request;
  integrationFrame(() => {
    try {
      const canvas = probeCanvas(receipt, undefined, request);
      if (!canvas) return;
      const context = canvasSnapshot(canvas);
      for (let i = 0; i < points.length; i += 6) {
        const [x,y,screenX,screenY,sample_index,source_weight] = points.slice(i,i+6);
        const rgba = context.getImageData(Math.floor(screenX),Math.floor(screenY),1,1).data;
        report({event:'iced.surface.canvas_pixel',control,sample_index,sample_x:x,sample_y:y,
          canvas_x:screenX,canvas_y:screenY,source_weight,
          sample_rgba:(rgba[0]|rgba[1]<<8|rgba[2]<<16|rgba[3]<<24)>>>0}, fields);
      }
    } finally {
      if (integrationState === receipt.owner && integrationState.boundaryPending === request) {
        integrationState.boundaryPending = undefined;
        const next = integrationState.boundaryLatest;
        integrationState.boundaryLatest = undefined;
        if (next) runBoundaryPixels(next);
      }
    }
  });
}

/// Convert a valid CSS rectangle into backing pixels or throw on invalid geometry.
function canvasPixelBounds(canvas, cssBounds, control) {
  const css = canvas.getBoundingClientRect();
  if (![canvas.width, canvas.height, css.width, css.height].every(value => Number.isFinite(value) && value > 0) ||
      ![css.x, css.y].every(Number.isFinite) ||
      cssBounds.length !== 4 || !cssBounds.every(Number.isFinite) || cssBounds[2] <= 0 || cssBounds[3] <= 0) {
    throw new Error('invalid canvas or CSS probe dimensions');
  }
  const scaleX = canvas.width / css.width, scaleY = canvas.height / css.height;
  const pixels = [cssBounds[0] * scaleX, cssBounds[1] * scaleY, cssBounds[2] * scaleX, cssBounds[3] * scaleY];
  report({event: 'integration.canvas_probe_geometry', control, detail: 'css-to-backing-pixels',
    canvas: [canvas.width, canvas.height], css: [css.width, css.height], css_bounds: cssBounds, pixel_bounds: pixels});
  return pixels;
}

// Bounded acceptance-only sampling of the actual composited canvas. The six
// entries retain only the latest draw and two active captures; this never
// schedules application redraws or influences operation admission.
/// Issue a measurement token for one of six tracked actions, returning zero while pending, after 32
/// attempts or when ineligible.
export function mmltkIntegrationPrimaryAction(control, label, active, dark, facts) {
  const owner = integrationState;
  if (!owner || !integrationDriver) return 0;
  if (facts.length !== 25 || !facts.every(Number.isFinite) || facts[8] <= 0 || facts[13] < 0 || facts[17] < facts[18]/2 || facts[18] <= 0 ||
      Math.min(facts[2], facts[3]) <= 2*Math.max(facts[17], facts[18]+facts[13])) return 0;
  let state = owner.primaryActions.get(control);
  if (!state || state.label !== label || state.active !== active || state.dark !== dark ||
      state.latest[2] !== facts[2] || state.latest[3] !== facts[3] || state.latest[8] !== facts[8] ||
      facts.some((value,index) => index >= 10 && state.latest[index] !== value)) {
    if (!state && owner.primaryActions.size === 6) return 0;
    state = {label, active, dark, captures: 0, attempts: 0, firstContour: undefined,
      latest: new Float64Array(facts.length), input: owner.primaryInput, request: undefined};
    owner.primaryActions.set(control, state);
  }
  // Layout/viewport facts are only an invalidation key, never canvas positions.
  // The full viewport (not its intersection) detects even fully visible scrolls.
  let changed = state.input !== owner.primaryInput;
  for (let index = 0; index < 9; ++index) changed ||= state.latest[index] !== facts[index];
  if (state.completed && !state.notified) changed ||= !sameGeometry(state.completed.geometry, canvasGeometry());
  if (changed) {
    if (state.completed && !state.notified) { state.captures = 0; state.firstContour = undefined; }
    state.request = undefined; state.completed = undefined; state.attempts = 0; state.input = owner.primaryInput;
  }
  state.latest.set(facts);
  if (state.captures >= (active ? 2 : 1) || state.attempts >= 32 || state.request) return 0;
  if (state.firstContour && !primarySegmentsMoved(facts[9], state.firstContour.phase)) return 0;
  const token = ++owner.primarySequence;
  state.request = {token, input: owner.primaryInput, geometry: canvasGeometry(), bounds: undefined};
  ++state.attempts;
  return token;
}

/// Track the current workflow page and UI scale for button measurements.
export function mmltkIntegrationPrimaryPage(control, scale) {
  const owner = integrationState;
  if (!owner || !integrationDriver) return;
  if (owner.primaryPage !== control || owner.primaryScale !== scale) {
    owner.primaryPage = control;
    owner.primaryScale = scale;
    ++owner.primaryInput;
  }
}

/// Consume a matching token once after one idle or two active captures if input and canvas geometry
/// still match.
export function mmltkIntegrationPrimaryActionCurrent(control, token) {
  const owner = integrationState, state = owner?.primaryActions.get(control);
  const completed = state?.completed;
  const current = !!owner && !!integrationDriver && !!completed && completed.token === token &&
    !state.notified && state.captures >= (state.active ? 2 : 1) &&
    completed.input === owner.primaryInput && sameGeometry(completed.geometry, canvasGeometry());
  if (current) state.notified = true;
  return current;
}

/// Require visible phase displacement accounting for the ten repeating dashes.
function primarySegmentsMoved(phase, previous) {
  const turn = (phase - previous + 1) % 1, shift = turn % 0.1;
  return turn >= 0.025 && turn < 0.25 && Math.min(shift, 0.1 - shift) >= 0.018;
}

/// Compare the second painted ring with the first rotated by the reported motion.
function primaryContourAdvanced(first, phase, ring) {
  const samples = ring.length;
  const shift = Math.round(((phase-first.phase+1)%1)*samples);
  let expectedChanges = 0, differences = 0;
  for (let i=0; i<samples; ++i) {
    const rotated = first.ring[(i+samples-shift)%samples];
    expectedChanges += Number(first.ring[i] !== rotated);
    differences += Number(ring[i] !== rotated);
  }
  return expectedChanges > 0 && differences <= expectedChanges*0.4;
}

/// Measure Euclidean distance in RGB byte space.
function rgbDistance(pixel, color) {
  return Math.hypot(pixel[0]-color[0], pixel[1]-color[1], pixel[2]-color[2]);
}

/// Build color tests for the action's animated band and ordinary edge. Include the blended
/// antialiased range of both the fill and edge.
function primaryBandColors(facts) {
  /// Expand three normalized paint components into byte-scale RGB.
  const rgb = offset => Array.from(facts.subarray(offset, offset+3), value => value*255);
  const ink = rgb(10), fill = rgb(14), outline = rgb(19), focus = rgb(22);
  const delta = outline.map((channel,i) => channel-fill[i]);
  const lengthSquared = delta.reduce((sum, channel) => sum+channel*channel, 0);
  /// Measure distance to the ordinary fill-outline blend or focus color.
  const ordinary = pixel => {
    const fraction = lengthSquared === 0 ? 0 : Math.max(0, Math.min(1,
      ((pixel[0]-fill[0])*delta[0] + (pixel[1]-fill[1])*delta[1] + (pixel[2]-fill[2])*delta[2])/lengthSquared));
    const edge = Math.hypot(pixel[0]-fill[0]-fraction*delta[0],
      pixel[1]-fill[1]-fraction*delta[1], pixel[2]-fill[2]-fraction*delta[2]);
    return Math.min(edge, rgbDistance(pixel,focus));
  };
  /// Require stronger agreement with active ink than with the ordinary background.
  const painted = (pixel, backgroundDistance) => {
    const distance = rgbDistance(pixel,ink);
    return distance <= 65 && distance+2 < backgroundDistance;
  };
  return {ink, fill, outline, ordinary, painted};
}

/// Recheck measured button geometry after presentation and sample the visible contour.
export function mmltkIntegrationPrimaryActionMeasured(control, token, measured, callback) {
  if (!integrationState || !integrationDriver) { callback('invalidated', false); return; }
  const completed = integrationCompletion(callback), owner = integrationState;
  const state = owner?.primaryActions.get(control), request = state?.request;
  /// Reject changed input, driver, request identity or canvas geometry.
  const current = () => integrationState === owner && !!integrationDriver &&
    owner.primaryActions.get(control) === state && state.request === request &&
    request.input === owner.primaryInput && sameGeometry(request.geometry, canvasGeometry());
  if (!request || request.token !== token) { completed('invalidated'); return; }
  /// Clear only this pending request before reporting the result and active state.
  const retire = (outcome) => {
    if (state.request === request) state.request = undefined;
    completed(outcome, state.active);
  };
  if (!current()) { retire('invalidated'); return; }
  const facts = state.latest;
  const [outerX, outerY, outerW, outerH, x, y, w, h, clipX, clipY, clipW, clipH, tx, ty, tw, th] = measured;
  const canvas = request.geometry.canvas;
  // The renderer's hint can remain at device scale while the application
  // changes UI scale. Measured widget positions are logical; convert them
  // through the applied UI scale and the actual canvas backing dimensions.
  const scale = owner.primaryScale * canvas.width / request.geometry.css[2];
  const scaleY = owner.primaryScale * canvas.height / request.geometry.css[3];
  const contained = measured.length === 16 && Array.from(measured).every(Number.isFinite) &&
    Math.abs(w-facts[2]) < 0.01 && Math.abs(h-facts[3]) < 0.01 &&
    x>=outerX && y>=outerY && Math.abs(2*(x-outerX)+w-outerW)<.01 && Math.abs(2*(y-outerY)+h-outerH)<.01 &&
    tw>0 && th>0 && tx>=x-.01 && ty>=y-.01 && tx+tw<=x+w+.01 && ty+th<=y+h+.01 &&
    clipW > 0 && clipH > 0 &&
    Number.isFinite(scale) && Number.isFinite(scaleY) && scale > 0 && scaleY > 0 &&
    outerX >= Math.max(clipX,0) && outerY >= Math.max(clipY,0) &&
    outerX+outerW <= Math.min(clipX+clipW,canvas.width/scale) &&
    outerY+outerH <= Math.min(clipY+clipH,canvas.height/scaleY);
  if (!contained) { retire('invalidated'); return; }
  if (!request.bounds) {
    request.bounds = Float64Array.from(measured);
    // Re-measure after presentation. A pending capture is the only reason for
    // this second traversal; no tree walk occurs after evidence is complete.
    integrationFrame(() => integrationFrame(() => {
      if (!current()) { retire('invalidated'); return; }
      request.verifyReady = true;
      completed('measure');
    }));
    return;
  }
  if (!request.verifyReady || !request.bounds.every((value,index) => value === measured[index])) { retire('invalidated'); return; }
  // The final widget operation and this read run in the same browser turn.
  // Navigation, clipping, growth and programmatic scrolling cannot pair an
  // old position with a newly composited region.
  const phase = facts[9];
  if (state.firstContour && !primarySegmentsMoved(phase,state.firstContour.phase)) {
    retire('retry'); return;
  }
  const draw = state;
  try {
      const snapshot = canvasSnapshot(canvas);
      const pixels = snapshot.getImageData(Math.floor(x*scale), Math.floor(y*scaleY), Math.ceil((x+w)*scale)-Math.floor(x*scale), Math.ceil((y+h)*scaleY)-Math.floor(y*scaleY));
      /// Read the RGB triplet at a local position in the captured button raster.
      const at = (px,py) => {
        const ix = Math.floor((x+px)*scale)-Math.floor(x*scale), iy = Math.floor((y+py)*scaleY)-Math.floor(y*scaleY);
        return pixels.data.subarray((iy*pixels.width+ix)*4,(iy*pixels.width+ix)*4+3);
      };
      const core = at(Math.max(facts[13], facts[18])+facts[18]*2, h/2);
      const colors = primaryBandColors(facts);
      const coreCorrect = rgbDistance(core, colors.fill) <= 6;
      const corner = facts[17], band = facts[18], halfBand = band/2;
      const straight = [w-2*corner, h-2*corner], radius = corner-halfBand, arc = Math.PI*radius/2;
      const perimeter = 2*(straight[0]+straight[1])+4*arc;
      /// Map perimeter distance to a rounded-edge point and outward normal.
      const point = distance => {
        for (let side=0; side<4; ++side) {
          const length = straight[side%2];
          if (distance <= length) return [[corner+distance,halfBand,0,-1],[w-halfBand,corner+distance,1,0],[w-corner-distance,h-halfBand,0,1],[halfBand,h-corner-distance,-1,0]][side];
          distance -= length;
          if (distance <= arc) {
            const center = [[w-corner,corner],[w-corner,h-corner],[corner,h-corner],[corner,corner]][side];
            const angle = -Math.PI/2+side*Math.PI/2+distance/radius;
            return [center[0]+radius*Math.cos(angle),center[1]+radius*Math.sin(angle),Math.cos(angle),Math.sin(angle)];
          }
          distance -= arc;
        }
        return [corner,halfBand,0,-1];
      };
      const samples = 400, ring = new Uint8Array(samples);
      let mismatch = 0, compared = 0, bandLeaks = 0, paintedSamples = 0;
      for (let index=0;index<samples;++index) {
        const fraction = (index+0.5)/samples, [px,py,nx,ny] = point(fraction*perimeter);
        const offset = halfBand+band;
        const pixel = at(px,py), inner = at(px-nx*offset,py-ny*offset);
        bandLeaks += Number(colors.painted(inner, colors.ordinary(inner)));
        const ordinary = colors.ordinary(pixel);
        const isBlue = colors.painted(pixel, ordinary);
        paintedSamples += Number(isBlue);
        ring[index] = Number(isBlue);
        const within = ((fraction-phase)%0.1+0.1)%0.1;
        // Ignore AA and a single compositor-frame ambiguity at a moving end.
        if (!draw.active || Math.min(within, Math.abs(within-0.05), 0.1-within)*perimeter > 3) {
          ++compared;
          mismatch += Number(draw.active && within < 0.05 ? !isBlue : isBlue || ordinary > 18);
        }
      }
      let segments = 0;
      const lengths = [];
      for (let i=0;i<samples;++i) if (ring[i] && !ring[(i+samples-1)%samples]) {
        ++segments;
        let length=1;
        while (length<samples && ring[(i+length)%samples]) ++length;
        lengths.push(length);
      }
      const moved = !state.firstContour || primaryContourAdvanced(state.firstContour, phase, ring);
      const valid = moved && coreCorrect && bandLeaks===0 && mismatch<=compared*0.12 &&
        (draw.active ? segments===10 && lengths.every(length=>length>=15 && length<=25) : paintedSamples===0);
      if (!valid) {
        report({event:'integration.primary_action.rejected',control,detail:'primary action canvas mismatch',label:draw.label,
          active:draw.active,dark:draw.dark,segments,lengths,core:Array.from(core),mismatch,compared,band_leaks:bandLeaks,phase,moved,
          scale,scale_y:scaleY,ui_scale:owner.primaryScale,draw_scale:facts[8],
          screen_bounds:[x,y,w,h],draw_bounds:Array.from(facts.subarray(0,8)),measured_bounds:Array.from(measured),
          edge_pixels:[[w/2,1.5],[w-1.5,h/2],[w/2,h-1.5],[1.5,h/2]].map(([px,py])=>Array.from(at(px,py))),
          canvas:[canvas.width,canvas.height],css:request.geometry.css});
        retire('retry');
        return;
      }
      report({event:'integration.primary_action.pixels',control,label:draw.label,active:draw.active,dark:draw.dark,phase,
        segments,lengths,core:Array.from(core),mismatch,compared,band_leaks:bandLeaks,width:w,height:h,scale,scale_y:scaleY,
        blue:colors.ink,fill:colors.fill,outline:colors.outline,screen_bounds:[x,y,w,h],
        frame_bounds:[outerX,outerY,outerW,outerH],clip_bounds:[clipX,clipY,clipW,clipH],label_bounds:[tx,ty,tw,th]});
      state.firstContour = state.active && state.captures === 0 ? {phase, ring} : undefined;
      ++state.captures;
      state.completed = request;
      retire(state.captures >= (state.active ? 2 : 1) ? 'observed' : 'retry');
    } catch (error) {
      report({event:'integration.failed',control,detail:`primary action canvas read: ${error}`});
      retire('failed');
    }
}

// Completed-layer oracle, independent of Rust caption caches and font shaping.
// Backing-pixel coordinates bypass CSS conversion. Each of seven cases retains
// at most eight bounded Det/hidden patches; proof never crosses patch identities.
/// Compare bounded caption patches across detection, hidden and ground-truth layers.
function workflowCaptionPixels(owner, canvas, snapshot, control, stage, caseIndex, patches) {
  if (stage < 0) return;
  if (!Number.isInteger(stage) || stage > 8 || !Number.isInteger(caseIndex) || caseIndex < 0 || caseIndex > 6 ||
      patches.length > 80 || patches.length % 10 || !patches.every(Number.isFinite)) {
    throw new Error('invalid workflow caption probe');
  }
  const evidence = owner.workflowCaptions ??= {cases: new Array(7)};
  const geometry = JSON.stringify(patches);
  let entry = evidence.cases[caseIndex];
  if (!entry || entry.geometry !== geometry || stage === 0) {
    entry = {geometry, patches: Array.from({length: patches.length / 10}, () => ({}))};
    evidence.cases[caseIndex] = entry;
  }
  /// Check channel differences against the supplied byte tolerance.
  const matches = (pixels, offset, rgb, tolerance = 1) =>
    rgb.every((channel, index) => Math.abs(channel - pixels[offset + index]) <= tolerance);
  /// Compare two RGB samples at the same offset within three levels.
  const samePixel = (left, right, offset) =>
    Math.abs(left[offset] - right[offset]) <= 3 &&
    Math.abs(left[offset + 1] - right[offset + 1]) <= 3 &&
    Math.abs(left[offset + 2] - right[offset + 2]) <= 3;
  /// Convert a normalized sRGB component to linear light.
  const linear = value => value <= .04045 ? value / 12.92 : ((value + .055) / 1.055) ** 2.4;
  /// Choose dark or light caption ink from weighted background brightness.
  const foreground = rgb => rgb[0] / 255 * .2126 + rgb[1] / 255 * .7152 + rgb[2] / 255 * .0722 > .55 ? 0 : 255;
  /// Reject unexpected layer colors and collect background and glyph coverage.
  const inspectLayer = (pixels, rgb) => {
    const ink = foreground(rgb);
    const channel = rgb.reduce((best, value, index) => Math.abs(ink - value) > Math.abs(ink - rgb[best]) ? index : best, 0);
    const delta = ink - rgb[channel];
    let backgrounds = 0;
    const glyphs = [], inkPixels = [];
    for (let offset = 0; offset < pixels.length; offset += 4) {
      const alpha = delta === 0 ? 0 : (pixels[offset + channel] - rgb[channel]) / delta;
      const linearBackground = linear(rgb[channel] / 255);
      const linearDelta = ink / 255 - linearBackground;
      const linearAlpha = linearDelta === 0 ? 0 :
        (linear(pixels[offset + channel] / 255) - linearBackground) / linearDelta;
      const encodedBlend = rgb.every((value, index) =>
        Math.abs(pixels[offset + index] - (value + alpha * (ink - value))) <= 3);
      const linearBlend = rgb.every((value, index) =>
        Math.abs(linear(pixels[offset + index] / 255) -
          (linear(value / 255) + linearAlpha * (ink / 255 - linear(value / 255)))) <= .015);
      if (pixels[offset + 3] !== 255 || alpha < -.02 || alpha > 1.02 || (!encodedBlend && !linearBlend)) {
        throw new Error('workflow caption contains another layer or loses its expected colors');
      }
      backgrounds += Number(matches(pixels, offset, rgb));
      if (!matches(pixels, offset, rgb, 3)) inkPixels.push(offset);
      if (Math.abs(delta) > 24 && Math.max(Math.abs(pixels[offset] - ink), Math.abs(pixels[offset + 1] - ink),
        Math.abs(pixels[offset + 2] - ink)) <= 24) glyphs.push(offset);
    }
    if (!backgrounds) throw new Error('workflow caption explicit RGB is absent from its patch');
    return {backgrounds, glyphs, inkPixels};
  };
  const mode = stage % 4;
  let backgrounds = 0, glyphs = 0, compared = 0;
  for (let offset = 0; offset < patches.length; offset += 10) {
    const bounds = patches.slice(offset, offset + 4);
    const gtRgb = patches.slice(offset + 4, offset + 7), detRgb = patches.slice(offset + 7, offset + 10);
    if (bounds[2] <= 0 || bounds[3] <= 0 || bounds[2] > 512 || bounds[3] > 60 ||
        [...gtRgb, ...detRgb].some(value => value < 0 || value > 255 || !Number.isInteger(value))) {
      throw new Error('invalid workflow caption patch');
    }
    const left = Math.ceil(bounds[0]), top = Math.ceil(bounds[1]);
    const right = Math.floor(bounds[0] + bounds[2]), bottom = Math.floor(bounds[1] + bounds[3]);
    if (left < 0 || top < 0 || right > canvas.width || bottom > canvas.height || right <= left || bottom <= top ||
        (right - left) * (bottom - top) > 32768) throw new Error('workflow caption patch is outside its bounded canvas region');
    const pixels = snapshot.getImageData(left, top, right - left, bottom - top).data;
    const index = offset / 10;
    if (mode === 1) entry.patches[index] = {};
    const patch = entry.patches[index];
    if (mode === 1) {
      const observed = inspectLayer(pixels, detRgb);
      backgrounds += observed.backgrounds;
      patch.det = pixels;
      patch.detGlyphs = observed.inkPixels;
      patch.detBackgrounds = observed.backgrounds;
    } else if (mode === 2) {
      for (let pixel = 0; pixel < pixels.length; pixel += 4) {
        if (matches(pixels, pixel, gtRgb) || matches(pixels, pixel, detRgb)) {
          throw new Error('hidden validation captions retained layer background pixels');
        }
      }
      if (patch.detGlyphs?.some(pixel => samePixel(pixels, patch.det, pixel))) {
        throw new Error('hidden validation captions retained detection glyph pixels');
      }
      patch.hidden = pixels;
    } else if (mode === 3) {
      const observed = inspectLayer(pixels, gtRgb);
      backgrounds += observed.backgrounds;
      glyphs += observed.glyphs.length;
      if (patch.hidden && observed.inkPixels.some(pixel => samePixel(patch.hidden, pixels, pixel))) {
        throw new Error('hidden validation captions retained ground-truth glyph pixels');
      }
      patch.gtBackgrounds = observed.backgrounds;
      patch.gtGlyphs = observed.glyphs.length;
    } else if (stage > 0 && patch.det && patch.hidden && patch.gtBackgrounds) {
      if (pixels.length !== patch.det.length || pixels.some((channel, index) => channel !== patch.det[index])) {
        throw new Error('detection captions do not completely cover ground-truth captions');
      }
      compared += pixels.length / 4;
      patch.verified = patch.detBackgrounds > 0 && patch.gtGlyphs > 0;
    }
  }
  const verified = evidence.cases.reduce((count, value) => count +
    (value?.patches.filter(patch => patch.verified).length ?? 0), 0);
  report({event: 'integration.workflow.caption_pixels', control, stage, case: caseIndex,
    patches: entry.patches.length, backgrounds, glyphs, compared, verified});
  if (stage === 8 && caseIndex === 6 && verified === 0) {
    throw new Error('workflow did not verify overlapping GT glyphs and detection captions');
  }
}

/// Recognize a nontransparent pixel within three byte levels of the supplied RGB.
function matchesRgb(pixels, offset, color, start = 0) {
  return pixels[offset + 3] > 0 && Math.abs(pixels[offset] - color[start]) <= 3
    && Math.abs(pixels[offset + 1] - color[start + 1]) <= 3
    && Math.abs(pixels[offset + 2] - color[start + 2]) <= 3;
}

/// Classify antialiased ink along the declared foreground-background color segment.
function inkMatcher(background, foreground) {
  const dr = foreground[0] - background[0], dg = foreground[1] - background[1], db = foreground[2] - background[2];
  const norm = dr * dr + dg * dg + db * db;
  return (pixels, offset) => {
    if (norm < 1 || !pixels[offset+3]) return false;
    const r = pixels[offset] - background[0], g = pixels[offset+1] - background[1], b = pixels[offset+2] - background[2];
    const fraction = (r * dr + g * dg + b * db) / norm;
    return fraction >= .35 && fraction <= 1.05 &&
      Math.max(Math.abs(r - fraction * dr), Math.abs(g - fraction * dg), Math.abs(b - fraction * db)) <= 4;
  };
}

/// Read only backing pixels fully enclosed by the control rectangle.
function controlPixels(canvas, [x, y, width, height], sample) {
  const left = Math.ceil(x), top = Math.ceil(y);
  const right = Math.floor(x + width), bottom = Math.floor(y + height);
  if (left < 0 || top < 0 || right > canvas.width || bottom > canvas.height
      || right <= left || bottom <= top) throw new Error('control clipped');
  return (sample ?? canvasSnapshot(canvas)).getImageData(left, top, right - left, bottom - top).data;
}

// Scratch acceptance samples the real Iced checkbox, custom-source button and
// Resume choice separately after reveal. Native state never substitutes for ink.
/// Inspect the revealed from-scratch control against its resting palette and mode.
export function mmltkIntegrationScratchPixels(control, cssBounds, palette, stage, index, completed) {
  completed = integrationCompletion(completed);
  const owner = integrationState;
  cssBounds = Array.from(cssBounds);
  palette = Array.from(palette);
  if (!owner || !integrationDriver) { completed('failed'); return; }
  // Inspect the resting state even when the previous step clicked this control.
  const surface = document.querySelector('canvas');
  if (surface) surface.dispatchEvent(integrationPointer(surface.getBoundingClientRect(), 0, 0, 'pointermove', 0));
  integrationFrame(() => integrationFrame(() => {
    if (integrationState !== owner) { completed('invalidated'); return; }
    try {
      const expected = ['train.model.from_scratch', 'train.model.custom_weights', 'train.model.resume'];
      if (stage < 0 || stage > 3 || control !== expected[index]) throw new Error('scratch pixel identity');
      const canvas = document.querySelector('canvas');
      if (palette.length !== 32) throw new Error('missing scratch control colors');
      const pixels = controlPixels(canvas, canvasPixelBounds(canvas, cssBounds, control));
      const sampled = pixels.length / 4;
      const counts = Array(8).fill(0);
      for (let i = 0; i < pixels.length; i += 4) {
        for (let role = 0; role < counts.length; ++role) {
          if (matchesRgb(pixels, i, palette, role * 4)) ++counts[role];
        }
      }
      const [mark, outline, ordinary, ordinaryInk, disabled, disabledInk, selected, selectedInk] = counts;
      const matched = sampled >= 64 && (index === 0
        ? ordinaryInk >= 8 && (stage === 1 ? mark >= 8 : mark === 0 && outline >= 8)
        : index === 1 ? ordinary * 2 > sampled && ordinaryInk >= 8
        : stage < 2 ? disabled * 2 > sampled && disabledInk >= 8 && ordinaryInk === 0
        : selected * 2 > sampled && selectedInk >= 8);
      report({event:'integration.scratch.pixels',control,stage,index,sampled,matched,
        mark,outline,ordinary,ordinary_ink:ordinaryInk,disabled,disabled_ink:disabledInk,selected,selected_ink:selectedInk});
      completed(matched ? 'observed' : 'failed', sampled, Math.max(...counts));
    } catch (error) {
      report({event:'integration.failure',control,detail:String(error)});
      completed('failed');
    }
  }));
}

/// Sample the presented workflow region, invalidating resized or inconsistent measurements.
export function mmltkIntegrationWorkflowPixels(control, cssBounds, chart, progressFacts, source, presentation,
  captionStage, captionCase, captionPatches, completed, galleryTile, confidence, restoredAtlas = false, curve = []) {
  const owner = integrationState, driver = integrationDriver;
  completed = integrationCompletion(completed, owner, driver);
  if (!owner || !driver) { completed('failed'); return; }
  const progress = progressFacts.length !== 0;
  const widget = chart || progress;
  const measuredCanvas = widget ? canvasGeometry() : undefined;
  const receipt = widget ? undefined : mmltkIntegrationProbe(control);
  const identity = widget ? undefined : {control, source, presentation};
  if (!widget && !probeCanvas(receipt, completed, identity)) return;
  // Wasm slices are borrowed only for this synchronous call.
  progressFacts = Array.from(progressFacts);
  cssBounds = Array.from(cssBounds);
  captionPatches = Array.from(captionPatches);
  galleryTile = Array.from(galleryTile);
  confidence = Array.from(confidence);
  curve = Array.from(curve);
  // Widget layout precedes the browser compositor. Sample the completed canvas
  // after two presentation opportunities, with bounded retries owned by Rust.
  integrationFrame(() => integrationFrame(() => {
    if (integrationState !== owner) { completed('invalidated'); return; }
    if (widget && !sameGeometry(measuredCanvas, canvasGeometry())) { completed('invalidated'); return; }
    const canvas = widget ? measuredCanvas.canvas : probeCanvas(receipt, completed, identity);
    if (!canvas) return;
    try {
      if (control === 'explore.gallery.workspace') {
        if (widget || galleryTile.length !== 5 || !galleryTile.every(Number.isFinite)
            || !Number.isInteger(galleryTile[0]) || galleryTile[0] < 0) {
          throw new Error('missing ready gallery tile');
        }
        const rectangle = galleryTile.slice(1);
        if (rectangle[0] < 0 || rectangle[1] < 0 || rectangle[2] < 8 || rectangle[3] < 8
            || rectangle[0] + rectangle[2] > canvas.width || rectangle[1] + rectangle[3] > canvas.height) {
          throw new Error('ready gallery tile outside canvas');
        }
        const sample = sampleReadyCard(canvasSnapshot(canvas), rectangle, true);
        const sampled = sample.width * sample.height;
        const matched = sample.matched && sample.colored >= 12;
        report({event: 'integration.workflow.pixels', control, detail: 'validate-to-explore',
          a: String(source), b: String(presentation), c: String(sampled), d: String(sample.colored),
          ready_tile: true, compiled_index: galleryTile[0], matched,
          canvas_x: sample.x, canvas_y: sample.y, sample_width: sample.width, sample_height: sample.height});
        completed(matched ? 'observed' : 'failed', sampled, sample.colored);
        return;
      }
      if (chart) {
        // The plot area is a separate ID below the heading, legend and axes.
        // Expansion can measure the new frame before the plot publishes its camera.
        // Reacquire the projected ink if the two measurements belong to different layouts.
        if (curve.length < 12 || curve.length % 6 !== 0 || !curve.every(Number.isFinite)
            || curve[0] <= 0 || curve[1] <= 0 || curve[2] < 0
            || Math.abs(curve[0] + 2 * curve[2] - cssBounds[2]) > .01
            || Math.abs(curve[1] + 2 * curve[2] - cssBounds[3]) > .01) {
          completed('invalidated'); return;
        }
        cssBounds = [cssBounds[0] + curve[2], cssBounds[1] + curve[2], curve[0], curve[1]];
      }
      const [x,y,w,h] = canvasPixelBounds(canvas, cssBounds, control);
      if (chart && (x < 0 || y < 0 || x + w > canvas.width || y + h > canvas.height)) {
        completed('invalidated'); return;
      }
      const left = Math.max(0, Math.ceil(x + w * (widget ? 0 : 0.15)));
      const top = Math.max(0, Math.ceil(y + h * (widget ? 0 : 0.12)));
      const right = Math.min(canvas.width, Math.floor(x + w * (widget ? 1 : 0.85)));
      const bottom = Math.min(canvas.height, Math.floor(y + h * (widget ? 1 : 0.88)));
      if (right <= left || bottom <= top) throw new Error('workflow canvas region is not visible');
      const snapshot = canvasSnapshot(canvas);
      if (progress) {
        if (progressFacts.length !== 7 || !progressFacts.every(Number.isFinite) ||
            left !== Math.ceil(x) || right !== Math.floor(x + w) || top !== Math.ceil(y) || bottom !== Math.floor(y + h)) {
          completed('invalidated'); return;
        }
        const width = right - left, fraction = progressFacts[0];
        const row = snapshot.getImageData(left, Math.floor((top + bottom) / 2), width, 1).data;
        const expected = Math.round(width * fraction);
        /// Compare a progress-bar column with the specified fill or track color.
        const near = (col, first) => [0, 1, 2].every(channel =>
          Math.abs(row[4 * col + channel] - 255 * progressFacts[first + channel]) <= 8);
        let filled = 0, matched = fraction > 0 && fraction < 1;
        for (let col = 0; col < width; ++col) {
          const ink = near(col, 1);
          if (ink) ++filled;
          // Subpixel coverage at the fill edge is renderer-dependent.
          if (col < expected - 2 && !ink || col >= expected + 2 && !near(col, 4)) matched = false;
        }
        matched &&= filled > 0 && filled < width && Math.abs(filled - expected) <= 2;
        if (!matched) report({event:'integration.workflow.progress_evidence', control, expected, filled, width, css_bounds:cssBounds});
        if (matched) completed('observed', width, filled);
        else completed('invalidated');
        return;
      }
      if (confidence.length) {
        if (confidence.length !== 7 || !confidence.every(Number.isFinite) || confidence[1] <= 0
            || confidence[2] < 0 || confidence[3] >= 1 || confidence[4] <= 0 || confidence[5] <= 0) {
          throw new Error('missing paired raw detection confidence facts');
        }
        const pixels = snapshot.getImageData(x, y, w, h).data;
        const prior = owner.validationConfidence;
        let different = 0;
        if (captionCase === 6) {
          if (confidence[0] !== 0) throw new Error('confidence baseline is not zero');
          owner.validationConfidence = {pixels: new Uint8ClampedArray(pixels), width:w, height:h, clean:confidence[4], generation:confidence[5]};
        } else {
          if (!prior || prior.width !== w || prior.height !== h || prior.pixels.length !== pixels.length
              || prior.clean !== confidence[4] || prior.generation !== confidence[5]) throw new Error('confidence lost clean image or geometry');
          for (let i=0; i<pixels.length; i+=4) {
            if (Math.abs(pixels[i]-prior.pixels[i]) > 2 || Math.abs(pixels[i+1]-prior.pixels[i+1]) > 2 || Math.abs(pixels[i+2]-prior.pixels[i+2]) > 2) ++different;
          }
          if (captionCase === 7 && (confidence[0] !== 1 || different < 12)) throw new Error('confidence did not hide detection pixels');
          if (captionCase === 8 && (confidence[0] !== 0 || different !== 0)) throw new Error('lower confidence did not restore exact retained pixels');
        }
        report({event:'integration.validation_confidence_pixels', control, stage:captionCase,
          threshold:confidence[0], detections:confidence[1], minimum:confidence[2], maximum:confidence[3],
          clean:confidence[4], generation:confidence[5], revision:confidence[6], different, matched:true});
        completed('observed', pixels.length/4, pixels.length/4);
        return;
      }
      if (restoredAtlas) {
        // The clear atlas background is nonblack. Require chromatic image
        // pixels in each restored cell instead of counting that placeholder.
        const sample = sampleReadyCard(snapshot, [left, top, right-left, bottom-top], true);
        completed(sample.matched && sample.colored >= 12 ? 'observed' : 'failed',
          sample.width * sample.height, sample.colored);
        return;
      }
      workflowCaptionPixels(owner, canvas, snapshot, control, captionStage, captionCase, captionPatches);
      const pixels = snapshot.getImageData(left, top, right-left, bottom-top).data;
      let visible = 0, background = 0, probes = 0;
      if (chart) {
        // Flat min/max series may sit on the first or last row. Count only
        // colors independently confirmed inside a projected dot or stroke.
        const fill = curve.slice(3, 6).map(value => value * 255);
        const sx = w / curve[0], sy = h / curve[1];
        const confirmed = [];
        for (let i = 6; i < curve.length; i += 6) {
          const cx = x + sx * curve[i], cy = y + sy * curve[i+1];
          const dx = sx * curve[i+2], dy = sy * curve[i+2];
          if (dx <= 0 || dy <= 0 || cx - dx < x || cy - dy < y ||
              cx + dx > x + w || cy + dy > y + h) continue;
          const matches = inkMatcher(fill, curve.slice(i+3, i+6).map(value => value * 255));
          let found = false;
          for (let row = Math.max(top, Math.floor(cy - dy)); !found && row < Math.min(bottom, cy + dy); ++row) {
            for (let col = Math.max(left, Math.floor(cx - dx)); col < Math.min(right, cx + dx); ++col) {
              if (((col + .5 - cx) / dx) ** 2 + ((row + .5 - cy) / dy) ** 2 > 1) continue;
              const offset = 4 * ((row - top) * (right - left) + col - left);
              if (matches(pixels, offset)) {
                found = true;
                confirmed.push(matches);
                break;
              }
            }
          }
        }
        probes = confirmed.length;
        for (let offset = 0; offset < pixels.length; offset += 4) {
          if (matchesRgb(pixels, offset, fill)) {
            ++background;
            continue;
          }
          for (const matches of confirmed) {
            if (matches(pixels, offset)) { ++visible; break; }
          }
        }
        if (background < Math.max(right - left, bottom - top)) visible = 0;
      } else {
        for (let offset = 0; offset < pixels.length; offset += 4) {
          visible += Number(pixels[offset] + pixels[offset+1] + pixels[offset+2] > 60);
        }
      }
      if (chart && visible < 12) {
        // Bounded failure evidence from the same CPU snapshot; no second
        // canvas readback or production rendering dependency.
        const overview = new OffscreenCanvas(64, 36);
        const context = overview.getContext('2d');
        context.drawImage(owner.canvasScratch, x, y, w, h, 0, 0, 64, 36);
        const rgba = context.getImageData(0, 0, 64, 36).data;
        report({event: 'integration.workflow.plot_evidence', control,
          sampled: pixels.length / 4, visible, probes, background, width: 64, height: 36,
          rgba_base64: btoa(String.fromCharCode(...rgba))});
      }
      completed('observed', pixels.length/4, visible);
    } catch (error) {
      report({event:'integration.failure', control, detail:`workflow canvas read: ${error}`});
      completed('failed');
    }
  }));
}

/// Retain the latest displayed frame-rate sample independently of its image. A new meter layout
/// invalidates an outstanding pixel capture.
export function mmltkIntegrationFpsDraw(control, values) {
  if (!integrationState) return;
  const prior = integrationState.fpsDraw;
  if (prior?.control === control && values.length === prior.values.length &&
      values.every((value, index) => value === prior.values[index])) return;
  integrationState.fpsDraw = {control, values: Array.from(values)};
}

/// Check overlay values and exact draw identity before sampling frame rate.
export function mmltkIntegrationFpsCurrent(receipt, values) {
  const draw = integrationState?.fpsDraw;
  return probeCurrent(receipt) && draw?.control === receipt.control &&
    values.length === draw.values.length && values.every((value, index) => value === draw.values[index]);
}

/// Capture overlay dimensions and RGBA bytes, invalidating any older pending request.
export function mmltkIntegrationFpsPixels(receipt, values, uiScale, completed) {
  completed = integrationCompletion(completed);
  if (!integrationState) return;
  if (!integrationDriver) { completed('failed'); return; }
  const owner = integrationState;
  const draw = owner.fpsDraw;
  if (values.length !== 11 || !values.every(Number.isFinite) ||
      !Number.isFinite(uiScale) || uiScale <= 0) {
    completed('failed'); return;
  }
  if (!mmltkIntegrationFpsCurrent(receipt, values)) {
    completed('invalidated'); return;
  }
  // Requests have their own identity: retiring an old request must not retire a
  // replacement for the very same canvas, image receipt and counter sample.
  const pending = {receipt, draw, completed};
  const previous = owner.fpsPending;
  owner.fpsPending = pending;
  previous?.completed('invalidated');
  /// Require the original counter sample, pending request and canvas to remain current.
  const currentCanvas = () => {
    if (owner.fpsPending === pending && owner.fpsDraw === draw) return probeCanvas(receipt, completed);
    completed('invalidated');
  };
  integrationFrame(() => {
    try {
      const canvas = currentCanvas();
      if (!canvas) return;
      const [x, y, width, height, clipX, clipY, clipWidth, clipHeight] = draw.values;
      if (width <= 0 || height <= 0 || clipWidth <= 0 || clipHeight <= 0 ||
          x < clipX || y < clipY || x + width > clipX + clipWidth || y + height > clipY + clipHeight) {
        throw new Error('clipped FPS counter');
      }
      const bounds = canvasPixelBounds(canvas, [x, y, width, height].map(value => value * uiScale), receipt.control);
      const left = Math.ceil(bounds[0]), top = Math.ceil(bounds[1]);
      const right = Math.floor(bounds[0] + bounds[2]), bottom = Math.floor(bounds[1] + bounds[3]);
      const pixelWidth = right - left, pixelHeight = bottom - top;
      if (left < 0 || top < 0 || right > canvas.width || bottom > canvas.height ||
          pixelWidth <= 4 || pixelHeight <= 4 || pixelWidth * pixelHeight * 4 > 1048576) {
        throw new Error('invalid FPS capture extent');
      }
      const context = canvasSnapshot(canvas);
      const pixels = context.getImageData(left, top, pixelWidth, pixelHeight).data;
      if (!(pixels instanceof Uint8ClampedArray) || pixels.length !== pixelWidth * pixelHeight * 4) {
        throw new Error('incomplete FPS capture');
      }
      if (currentCanvas()) completed('observed', [pixelWidth, pixelHeight], pixels);
    } catch (_) {
      // Rust owns pixel classification and restore-before-failure reporting.
      completed('failed');
    } finally {
      if (integrationState === owner && owner.fpsPending === pending) owner.fpsPending = undefined;
    }
  });
}

/// Check visible class color or tool glyph against expected paint and availability.
export function mmltkIntegrationAnnotationSwatch(receipt, cssBounds,color,control,detail,button,callback) {
  const probe = admitProbe(receipt, callback);
  if (!probe) return;
  const {completed} = probe;
  cssBounds = Array.from(cssBounds);
  color = Array.from(color);
  probe.canvas.dispatchEvent(integrationPointer(probe.canvas.getBoundingClientRect(),0,0,'pointermove',0));
  integrationFrame(()=>integrationFrame(()=>{
    try{
      const canvas = probe.sample();
      if (!canvas) return;
      const bounds = canvasPixelBounds(canvas, cssBounds, control);
      // A transparent tool must show both its panel and the enabled or
      // disabled glyph. A blank patch of panel cannot prove capability.
      const pixels = button ? controlPixels(canvas, bounds) : canvasSnapshot(canvas)
        .getImageData(Math.floor(bounds[0] + bounds[2] / 2), Math.floor(bounds[1] + bounds[3] / 2), 1, 1).data;
      let matching = 0, offset = 0, ink = 0;
      for (let i = 0; i < pixels.length; i += 4) {
        if (button && matchesRgb(pixels, i, color, 3)) ++ink;
        if (matchesRgb(pixels, i, color)) {
          ++matching;
          offset = i;
        }
      }
      const sampled = pixels.length / 4;
      const matched = matching * 2 > sampled && (!button || ink >= 3);
      report({event:button?'integration.annotation_capability':'integration.annotation_swatch',control,detail,
        expected:color.slice(0,3),observed:Array.from(pixels.subarray(offset, offset + 4)),matching,sampled,matched,
        ...(button ? {expectedInk:color.slice(3), ink} : {})});
      completed('observed', 1,Number(matched));
    }catch(error){report({event:'integration.failure',detail:`annotation swatch read: ${error}`});completed('failed');}
  }));
}

/// Compare annotation samples against the displayed image, allowing filtered outlines.
export function mmltkIntegrationAnnotationPixels(receipt, cssBounds, extent, probes, sourceRevision, presentationRevision, callback) {
  const probe = admitProbe(receipt, callback, {control:'workflow.visual.workspace', source:sourceRevision, presentation:presentationRevision}, false);
  if (!probe) return;
  const {completed} = probe;
  cssBounds = Array.from(cssBounds);
  extent = Array.from(extent);
  probes = Array.from(probes);
  try {
    const {canvas} = probe;
    const bounds = canvasPixelBounds(canvas, cssBounds, 'annotation.workspace.surface');
    const context=canvasSnapshot(canvas);
    const scale=Math.min(bounds[2]/extent[0],bounds[3]/extent[1]);
    const ox=bounds[0]+(bounds[2]-extent[0]*scale)/2,oy=bounds[1]+(bounds[3]-extent[1]*scale)/2;
    const background = [48, 80, 112];
    /// Estimate color error including partial coverage over the known fixture background.
    const colorError = (pixels, offset, expected, filteredPalette) => {
      let gain = 1;
      let minimum = 0;
      const peak = Math.max(pixels[offset], pixels[offset + 1], pixels[offset + 2]);
      const low = Math.min(pixels[offset], pixels[offset + 1], pixels[offset + 2]);
      // Filtered thin outlines mix with the background. Strong chroma can
      // establish class hue directly; solid controls stay exact.
      if (filteredPalette && peak - low >= 127.5) {
        minimum = low;
        gain = 255 / (peak - low);
      }
      let error = Math.max(Math.abs(expected[0] - (pixels[offset] - minimum) * gain),
        Math.abs(expected[1] - (pixels[offset + 1] - minimum) * gain),
        Math.abs(expected[2] - (pixels[offset + 2] - minimum) * gain));
      if (scale < 1 && Math.max(...expected) !== Math.min(...expected)) {
        // The pixel-evidence PNG fixture is uniformly RGB(48,80,112). At
        // small scales an outline may only partially cover its strongest
        // screen pixel. Require a real contribution of the expected color
        // and the same coverage in every channel, within byte rounding.
        let dot = 0, norm = 0;
        for (let channel = 0; channel < 3; channel++) {
          const delta = expected[channel] - background[channel];
          dot += (pixels[offset + channel] - background[channel]) * delta;
          norm += delta * delta;
        }
        const coverage = norm > 0 ? dot / norm : 0;
        if (coverage >= scale / 2 && coverage <= 1) {
          let residual = 0;
          for (let channel = 0; channel < 3; channel++) {
            residual = Math.max(residual, Math.abs(pixels[offset + channel] -
              (background[channel] + coverage * (expected[channel] - background[channel]))));
          }
          if (residual <= 3) error = Math.min(error, residual / coverage);
        }
      }
      return error;
    };
    let matched=0;
    for(let i=0;i<probes.length;i+=7){
      const expected = probes.slice(i+2,i+5);
      const filteredPalette = scale < 1 && Math.max(...expected) === 255 && Math.min(...expected) === 0;
      // A one-source-pixel outline clipped by the image boundary can retain
      // strong class hue while downsampling mixes more of the underlying
      // image than an interior two-sided outline.
      const tolerance = filteredPalette ? Math.max(probes[i+5], 48) : probes[i+5];
      const x=Math.round(ox+probes[i]*scale),y=Math.round(oy+probes[i+1]*scale);
      const radius=Math.max(1,Math.ceil(probes[i+6]*scale));
      const left=Math.max(0,x-radius),top=Math.max(0,y-radius),width=Math.min(canvas.width-left,2*radius+1),height=Math.min(canvas.height-top,2*radius+1);
      let hit=false,best=[0,0,0],distance=Infinity;
      if(width>0&&height>0){
        const pixels=context.getImageData(left,top,width,height).data;
        for(let p=0;p<pixels.length;p+=4){const error=colorError(pixels,p,expected,filteredPalette);
          if(error<distance){distance=error;best=[pixels[p],pixels[p+1],pixels[p+2]];}
          if(error<=tolerance&&pixels[p+3]>0)hit=true;
        }
      }
      matched+=Number(hit);
      report({event:'integration.annotation_pixel',control:'annotation.workspace.surface',detail:'completed-canvas',a:String(sourceRevision),b:String(presentationRevision),c:String(probes[i]),d:String(probes[i+1]),expected,observed:best,error:distance,source_to_screen:scale,matched:hit});
    }
    completed('observed', probes.length/7,matched);
  } catch(error){report({event:'integration.failure',detail:`annotation canvas read: ${error}`});completed('failed');}
}

/// Return an image checksum for nonblack output and the highlighted button pixel count.
export function mmltkIntegrationUpscalePixels(receipt, imagePixels, buttonCss, primary, source, presentation, callback) {
  const probe = admitProbe(receipt, callback, {control:'explore.detail.workspace', source, presentation});
  if (!probe) return;
  const {completed} = probe;
  imagePixels = Array.from(imagePixels);
  buttonCss = Array.from(buttonCss);
  primary = Array.from(primary);
  integrationFrame(() => integrationFrame(() => {
    try {
      const canvas = probe.sample();
      if (!canvas) return;
      const buttonPixels = canvasPixelBounds(canvas, buttonCss, 'explore.detail.upscale');
      const scratch = new OffscreenCanvas(16, 16);
      const context = scratch.getContext('2d', {willReadFrequently: true});
      if (!context) throw new Error('missing Upscale diagnostic pixel reader');
      let checksum = 2166136261;
      let nonblack = 0;
      let highlighted = 0;
      for (let region = 0; region < 2; ++region) {
        context.clearRect(0, 0, 16, 16);
        context.drawImage(canvas, ...(region === 0 ? imagePixels : buttonPixels), 0, 0, 16, 16);
        const pixels = context.getImageData(0, 0, 16, 16).data;
        for (let i = 0; i < pixels.length; i += 4) {
          if (region === 0) {
            for (let c = 0; c < 4; ++c) checksum = Math.imul(checksum ^ pixels[i+c], 16777619) >>> 0;
            nonblack += Number(pixels[i+3] > 0 && Math.max(pixels[i], pixels[i+1], pixels[i+2]) > 8);
          } else {
            highlighted += Number(matchesRgb(pixels, i, primary) || (primary.length === 8 && matchesRgb(pixels, i, primary, 4)));
          }
        }
      }
      completed('observed', nonblack > 0 ? checksum : 0, highlighted);
    } catch (error) {
      report({event: 'integration.failure', control: 'explore.detail.workspace', detail: `Upscale canvas read: ${error}`, a:'0', b:'0', c:'0', d:'0'});
      completed('failed');
    }
  }));
}

/// Report rendered control styling with checkbox and label ink when applicable.
export function mmltkIntegrationRenderedStyle(control, semantic, red, green, blue, alpha, width, height, checkbox, indicator) {
  const owner = integrationState;
  if (!owner) return;
  checkbox = Array.from(checkbox);
  // The measured control was revealed and presented before this call.
  // Snapshot it before the driver's click changes hover and checked state.
  let markerInk = 0, labelInk = 0;
  if (semantic === 'benchmark-accent') {
    try {
      const canvas = document.querySelector('canvas');
      if (checkbox.length !== 16 || indicator.length !== 8) throw new Error('missing benchmark paint or geometry');
      const sample = canvasSnapshot(canvas);
      const matches = inkMatcher(checkbox.slice(12, 15).map(v => v * 255), checkbox.slice(0, 3).map(v => v * 255));
      /// Count pixels matching expected ink inside one indicator or label rectangle.
      const measure = start => {
        const rect = canvasPixelBounds(canvas, Array.from(indicator.slice(start, start + 4)), control);
        const pixels = controlPixels(canvas, rect, sample);
        let count = 0;
        for (let offset = 0; offset < pixels.length; offset += 4) if (matches(pixels, offset)) ++count;
        return count;
      };
      markerInk = measure(0);
      labelInk = measure(4);
    } catch (error) {
      report({event:'integration.failure', control, detail:`Benchmark canvas read: ${error}`});
    }
  }
  integrationFrame(() => {
    if (integrationState !== owner) return;
    const renderKey = ++integrationState.integrationRenderKey;
    report({
      event: 'integration.rendered_style',
      control,
      detail: semantic,
      a: String(red),
      b: String(green),
      c: String(blue),
      d: String(alpha),
      checkbox, marker_ink: markerInk, label_ink: labelInk,
      render_key: String(renderKey),
    });
    report({
      event: 'integration.rendered_control',
      control,
      detail: semantic,
      a: String(renderKey),
      b: String(width),
      c: String(height),
      d: String(window.devicePixelRatio),
      render_key: String(renderKey),
    });
  });
}

/// Dispatch mouse movement and button events to click the measured canvas position.
function integrationClick(canvas, rect, x, y) {
    const moved = integrationPointer(rect, x, y, 'pointermove', 0);
    const pressed = integrationPointer(rect, x, y, 'pointerdown', 1);
    const released = integrationPointer(rect, x, y, 'pointerup', 0);
    const moveAccepted = canvas.dispatchEvent(moved);
    const pressAccepted = canvas.dispatchEvent(pressed);
    const releaseAccepted = canvas.dispatchEvent(released);
    if (integrationState) report({
      event: 'integration.pointer_delivered',
      control: '',
      detail: document.activeElement === canvas ? 'canvas-active' : 'canvas-inactive',
      a: String(x),
      b: String(y),
      c: String(Number(moveAccepted) + Number(pressAccepted) + Number(releaseAccepted)),
      d: String(Number(moved.defaultPrevented) + Number(pressed.defaultPrevented) +
                Number(released.defaultPrevented)),
    });
}

/// Save inline styling and request positive CSS dimensions without changing backing resolution
/// directly. Let the ordinary resize observer deliver the layout change.
export function mmltkIntegrationCanvasSize(width, height) {
  if (!integrationDriver || ![width, height].every(Number.isFinite) || width <= 0 || height <= 0) return false;
  const canvas = document.querySelector('canvas');
  if (!canvas) return false;
  if (!integrationDriver.canvasSizing) {
    integrationDriver.canvasSizing = {canvas, properties: ['width', 'height'].map(name =>
      [name, canvas.style.getPropertyValue(name), canvas.style.getPropertyPriority(name)])};
  }
  if (integrationDriver.canvasSizing.canvas !== canvas) return false;
  canvas.style.setProperty('width', `${width}px`, 'important');
  canvas.style.setProperty('height', `${height}px`, 'important');
  return true;
}

/// Check that CSS geometry and backing dimensions have settled at the requested size.
export function mmltkIntegrationCanvasSizeSettled(width, height) {
  if (!integrationDriver) return false;
  const canvas = document.querySelector('canvas');
  if (!canvas || (integrationDriver.canvasSizing && integrationDriver.canvasSizing.canvas !== canvas)) return false;
  const bounds = canvas.getBoundingClientRect();
  return Math.abs(bounds.width - width) < 1 && Math.abs(bounds.height - height) < 1 &&
    Math.abs(canvas.width - width * window.devicePixelRatio) <= 1 &&
    Math.abs(canvas.height - height * window.devicePixelRatio) <= 1;
}

/// Restore the canvas styles retained before the temporary size override.
export function mmltkIntegrationRestoreCanvasSize() {
  const sizing = integrationDriver?.canvasSizing;
  if (!sizing) return;
  integrationDriver.canvasSizing = undefined;
  for (const [name, value, priority] of sizing.properties) {
    if (value) sizing.canvas.style.setProperty(name, value, priority);
    else sizing.canvas.style.removeProperty(name);
  }
}

/// Request a browser fullscreen transition and track its asynchronous settlement.
export function mmltkIntegrationFullscreen(enabled) {
  integrationDriver.integrationFullscreenSettled = false;
  const request = enabled ? document.documentElement.requestFullscreen() : document.exitFullscreen();
  const owner = integrationDriver;
  request.then(() => {
    if (integrationDriver !== owner) return;
    integrationDriver.integrationFullscreenSettled = true;
    if (integrationState) report({event: 'integration.atlas_window', control: 'explore.gallery.workspace',
      detail: enabled ? 'fullscreen' : 'restored', a: String(window.innerWidth),
      b: String(window.innerHeight), c: String(window.devicePixelRatio), d: String(Number(!!document.fullscreenElement))});
  }).catch(error => { if (integrationDriver !== owner || !integrationState) return; report({event: 'integration.failure', control: 'explore.gallery.workspace',
    detail: String(error) + '; visibility=' + document.visibilityState +
      '; focused=' + document.hasFocus() + '; enabled=' + document.fullscreenEnabled +
      '; activation=' + (navigator.userActivation?.isActive ?? 'unavailable'),
    a: '0', b: '0', c: '0', d: '0'}); });
}
// A real native compile owns this short resize sequence. Root observations are
// made during Iced draw; checks run on existing scenario events without input.
/// Start or verify a compile-time viewport change against native and presented geometry without
/// input.
export function mmltkIntegrationCompileResize(step, generation, revision, begin) {
  const owner = integrationState;
  if (!owner || !integrationDriver) return false;
  if (begin) {
    const canvas = document.querySelector('canvas');
    if (!canvas) return false;
    owner.compileResize = {step, generation, revision, inputs: 0,
      sequence: owner.windowTransition?.sequence ?? 0, viewport: [window.innerWidth, window.innerHeight]};
    report({event: 'integration.compile_resize_requested', control: 'train.compile_dataset.progress',
      step, generation, revision, sequence: owner.compileResize.sequence,
      viewport: owner.compileResize.viewport, fullscreen: !!document.fullscreenElement});
    if (step < 2) return mmltkIntegrationCanvasSize(step === 0 ? 480 : 960, step === 0 ? 900 : 720);
    mmltkIntegrationRestoreCanvasSize();
    mmltkIntegrationFullscreen(step === 2);
    return true;
  }
  const request = owner.compileResize;
  const transition = owner.windowDraw;
  const root = request?.root;
  const uiRoot = owner.windowRoot;
  const canvas = document.querySelector('canvas');
  /// Record why resize evidence is incomplete and return false.
  const waiting = (reason, facts = {}) => {
    report({event: 'integration.compile_resize_wait', control: 'train.compile_dataset.progress',
      step, generation, revision, reason, before_revision: request?.revision,
      request_sequence: request?.sequence, viewport: [window.innerWidth, window.innerHeight],
      prior_viewport: request?.viewport, fullscreen: !!document.fullscreenElement,
      fullscreen_settled: integrationDriver.integrationFullscreenSettled,
      inputs: request?.inputs, root, ui_root: uiRoot, transition, ...facts});
    return false;
  };
  if (!request || request.step !== step || request.generation !== generation || !canvas) return waiting('request');
  if (!root || !uiRoot || uiRoot.sequence <= request.sequence) return waiting('root');
  // Resize owns a new draw, while native progress may remain quiet during sync.
  // Require the current native facts in that draw without coupling it to another update.
  if (revision < request.revision || root.revision !== revision) return waiting('native-state');
  if (!transition || transition.sequence <= request.sequence || transition.sequence <= root.before_draw ||
      transition.sequence <= uiRoot.sequence ||
      transition.event !== 'iced.window.presented') return waiting('presentation');
  const css = canvas.getBoundingClientRect(), scale = window.devicePixelRatio;
  const sized = step < 2 ? mmltkIntegrationCanvasSizeSettled(step === 0 ? 480 : 960, step === 0 ? 900 : 720) :
    mmltkIntegrationFullscreenSettled(step === 2) && (window.innerWidth !== request.viewport[0] || window.innerHeight !== request.viewport[1]);
  const configured = window.mmltkIcedWindowState?.extent;
  const actualRoot = uiRoot.root;
  const covers = Array.isArray(actualRoot) && actualRoot.length === 4 &&
    actualRoot.every((value, index) => Math.abs(value - [root.x, root.y, root.width, root.height][index]) < 1) &&
    Math.abs(root.x) < 1 && Math.abs(root.y) < 1 &&
    Math.abs(root.width * root.scale - canvas.width) <= 2 && Math.abs(root.height * root.scale - canvas.height) <= 2;
  const facts = {step, generation, before_revision: request.revision, revision, root_revision: root.revision,
      request_sequence: request.sequence, root_before_draw: root.before_draw, ui_root_sequence: uiRoot.sequence,
      css: [css.width, css.height], backing: [canvas.width, canvas.height], viewport: [window.innerWidth, window.innerHeight],
      prior_viewport: request.viewport, configured, ui_root: actualRoot, root: [root.x, root.y, root.width, root.height],
      root_scale: root.scale, device_scale: scale, inputs: request.inputs, transition};
  if (!sized) return waiting(step < 2 ? 'canvas-size' : 'fullscreen-viewport', facts);
  if (!covers) return waiting('root-coverage', facts);
  if (request.inputs) return waiting('input', facts);
  if (transition.pending_resize) return waiting('pending-resize', facts);
  if (Math.abs(canvas.width - css.width * scale) > 1 || Math.abs(canvas.height - css.height * scale) > 1) return waiting('backing-size', facts);
  if (configured?.[0] !== canvas.width || configured?.[1] !== canvas.height) return waiting('configuration', facts);
  if (transition.width !== canvas.width || transition.height !== canvas.height) return waiting('presented-size', facts);
  report({event: 'integration.compile_resize', control: 'train.compile_dataset.progress', detail: JSON.stringify(facts)});
  owner.compileResize = undefined;
  return true;
}
/// Record the measured root and native revision during a compile draw.
export function mmltkIntegrationCompileRoot(generation, revision, x, y, width, height, scale) {
  const request = integrationState?.compileResize;
  if (!request || request.generation !== generation) return;
  request.root = {revision, x, y, width, height, scale, before_draw: integrationState.windowTransition?.sequence ?? 0};
}

/// Require both settled browser state and the requested fullscreen presence.
export function mmltkIntegrationFullscreenSettled(enabled) {
  return integrationDriver.integrationFullscreenSettled && !!document.fullscreenElement === enabled;
}

/// Queue a canvas click at finite coordinates or return zero if unavailable.
export function mmltkIntegrationClick(x, y) {
  const canvas = document.querySelector('canvas');
  if (!canvas || !Number.isFinite(x) || !Number.isFinite(y)) return 0;
  const rect = canvas.getBoundingClientRect();
  integrationMicrotask(() => integrationClick(canvas, rect, x, y));
  return 1;
}

/// Replace any pending click and wait for the requested positive source revision or an explicitly
/// allowed successor.
export function mmltkIntegrationClickAfterSurfaceDraw(x, y, control, sourceRevision, allowNewer) {
  if (!integrationDriver || !document.querySelector('canvas') || !Number.isFinite(x) || !Number.isFinite(y) ||
      typeof control !== 'string' || control.length === 0 ||
      !isU64Revision(sourceRevision) || sourceRevision <= 0n) return 0;
  integrationDriver.pendingSurfaceClick = {x, y, control, sourceRevision: BigInt(sourceRevision), allowNewer};
  dispatchIntegrationSurfaceClick();
  return 1;
}

/// Dispatch hover instead of a click on the exact requested surface revision.
export function mmltkIntegrationHoverAfterSurfaceDraw(x, y, control, sourceRevision) {
  if (!mmltkIntegrationClickAfterSurfaceDraw(x, y, control, sourceRevision, false)) return 0;
  integrationDriver.pendingSurfaceClick.hover = true;
  return 1;
}

/// Report the sweep boundary with sample counts and measured dimensions.
function reportSweepDispatch(detail, width, height) {
  mmltkIntegrationReport('integration.explore_sweep_dispatch', 'explore.gallery.workspace', detail, 64, 8, width, height);
}

/// Schedule 64 alternating pointer moves with a wheel event every eight samples.
export function mmltkIntegrationSweep(x, y, width, height) {
  const canvas = document.querySelector('canvas');
  if (!canvas || ![x, y, width, height].every(Number.isFinite) || width <= 0 || height <= 0) return 0;
  const rect = canvas.getBoundingClientRect();
  integrationMicrotask(() => {
    reportSweepDispatch('begin', width, height);
    for (let sample = 0; sample < 64; ++sample) {
      const ratio = sample / 63;
      const localX = x + width * (0.25 + 0.5 * (sample & 1));
      const localY = y + height * ratio;
      canvas.dispatchEvent(integrationPointer(rect, localX, localY, 'pointermove', 0));
      if ((sample & 7) === 7) {
        canvas.dispatchEvent(new WheelEvent('wheel', {
          bubbles: true,
          cancelable: true,
          clientX: rect.left + localX,
          clientY: rect.top + localY,
          deltaY: 96,
          deltaMode: WheelEvent.DOM_DELTA_PIXEL,
        }));
      }
    }
    reportSweepDispatch('complete', width, height);
  });
  return 1;
}

/// Deliver wheel input after establishing cursor position and requested modifier state.
export function mmltkIntegrationWheel(x, y, delta = -96, control = false, pixels = true) {
  const canvas = document.querySelector('canvas');
  if (!canvas || !Number.isFinite(x) || !Number.isFinite(y)) return 0;
  const rect = canvas.getBoundingClientRect();
  integrationMicrotask(() => {
    // Iced receives wheel deltas separately from its retained cursor/modifier state.
    try {
      if (control) {
        canvas.dispatchEvent(integrationPointer(rect, x, 1, 'pointermove', 0));
        integrationKey(canvas, 'keydown', 'Control', 'ControlLeft', true, false);
      }
      canvas.dispatchEvent(integrationPointer(rect, x, y, 'pointermove', 0));
      canvas.dispatchEvent(new WheelEvent('wheel', {
        bubbles: true,
        cancelable: true,
        clientX: rect.left + x,
        clientY: rect.top + y,
        deltaY: delta,
        ctrlKey: control,
        deltaMode: pixels ? WheelEvent.DOM_DELTA_PIXEL : WheelEvent.DOM_DELTA_LINE,
      }));
    } finally {
      if (control) integrationKey(canvas, 'keyup', 'Control', 'ControlLeft', false, false);
    }
  });
  return 1;
}

/// Complete after two animation frames or report invalidation when the driver retires. Leave the
/// camera and widget state untouched.
export function mmltkIntegrationPresentationSettled(completed) {
  const finish = integrationCompletion(completed, integrationDriver);
  integrationFrame(() => integrationFrame(() => finish('observed')));
}
/// Drive chart zoom or drag and allow rendering before completion.
export function mmltkIntegrationChartInput(x, y, width, height, pan, completed) {
  completed = integrationCompletion(completed);
  const canvas = document.querySelector('canvas');
  if (!canvas || ![x, y, width, height].every(Number.isFinite) || width <= 0 || height <= 0) {
    completed('failed'); return 0;
  }
  const rect = canvas.getBoundingClientRect();
  integrationMicrotask(() => {
    if (!pan) {
      integrationClick(canvas, rect, x + width / 2, y + height / 2);
      mmltkIntegrationPresentationSettled(completed);
      return;
    }
    const startX = x + width * 0.7, startY = y + height * 0.65;
    const endX = x + width * 0.8, endY = y + height * 0.72;
    canvas.dispatchEvent(integrationPointer(rect, startX, startY, 'pointermove', 0));
    canvas.dispatchEvent(integrationPointer(rect, startX, startY, 'pointerdown', 1));
    integrationFrame(() => {
      canvas.dispatchEvent(integrationPointer(rect, endX, endY, 'pointermove', 1));
      integrationFrame(() => {
        canvas.dispatchEvent(integrationPointer(rect, endX, endY, 'pointerup', 0));
        mmltkIntegrationPresentationSettled(completed);
      });
    });
  });
  return 1;
}

/// Schedule a slider drag only within the visible canvas bounds.
export function mmltkIntegrationSliderDrag(x, y, width, height) {
  const canvas = document.querySelector('canvas');
  if (!canvas || ![x, y, width, height].every(Number.isFinite) || width <= 0 || height <= 0) return 0;
  const rect = canvas.getBoundingClientRect();
  const localY = y + height * 0.5;
  if (x < 0 || x + width > rect.width || localY < 0 || localY >= rect.height) return 0;
  /// Dispatch one slider pointer stage and record its measured position.
  const dispatch = (position, type, buttons, stage) => {
    canvas.dispatchEvent(integrationPointer(rect, x + width * position, localY, type, buttons));
    if (integrationState) mmltkIntegrationReport(
      'integration.ui_scale_pointer', 'settings.ui_scale', stage, position, buttons, canvas.width, rect.width,
    );
  };
  integrationMicrotask(() => {
    canvas.dispatchEvent(integrationPointer(rect, x + width * 0.35, localY, 'pointermove', 0));
    dispatch(0.35, 'pointerdown', 1, 'pressed');
    integrationFrame(() => {
      dispatch(0.5, 'pointermove', 1, 'moved-1');
      integrationFrame(() => {
        dispatch(0.62, 'pointermove', 1, 'moved-2');
        integrationFrame(() => dispatch(0.62, 'pointerup', 0, 'released'));
      });
    });
  });
  return 1;
}

/// Send one keyboard event with explicit modifiers and report its dispatch result.
function integrationKey(canvas, type, key, code, control, shift) {
  const event = new KeyboardEvent(type, {
    bubbles: true,
    cancelable: true,
    composed: true,
    key,
    code,
    ctrlKey: control,
    shiftKey: shift,
  });
  const accepted = canvas.dispatchEvent(event);
  return Number(accepted) + Number(event.defaultPrevented);
}

/// Press modifiers before the requested key and release them after the shortcut.
function integrationKeyPress(canvas, name, code, control = false, shift = false) {
  // Winit reports modifier changes after their key event. Press modifiers
  // first so the following shortcut observes them.
  try {
    if (control) integrationKey(canvas, 'keydown', 'Control', 'ControlLeft', true, false);
    if (shift) integrationKey(canvas, 'keydown', 'Shift', 'ShiftLeft', control, true);
    integrationKey(canvas, 'keydown', name, code, control, shift);
    integrationKey(canvas, 'keyup', name, code, control, shift);
  } finally {
    if (shift) integrationKey(canvas, 'keyup', 'Shift', 'ShiftLeft', control, false);
    if (control) integrationKey(canvas, 'keyup', 'Control', 'ControlLeft', false, false);
  }
}

// Traverse the same cycle measured by Iced, park the pointer outside the
// choices, and allow the runtime to apply each normal Tab operation.
/// Traverse signed Tab stops with a final out-and-back check or activate current focus, rejecting
/// concurrent requests.
export function mmltkIntegrationWorkflowKeys(steps, activate, space, completed) {
  const owner = integrationDriver, canvas = document.querySelector('canvas');
  if (!owner || !canvas || owner.keyboardCompletion) { completed(false); return; }
  /// Complete the outstanding keyboard traversal once with its delivery result.
  const finish = success => {
    if (owner.keyboardCompletion !== finish) return;
    owner.keyboardCompletion = undefined;
    completed(success);
  };
  owner.keyboardCompletion = finish;
  /// Finish keyboard delivery after two animation frames.
  const settled = () => integrationFrame(() => integrationFrame(() => finish(true)));
  integrationMicrotask(() => {
    canvas.dispatchEvent(integrationPointer(canvas.getBoundingClientRect(), 0, 0, 'pointermove', 0));
    if (activate) {
      integrationKeyPress(canvas, space ? ' ' : 'Enter', space ? 'Space' : 'Enter');
      settled();
      return;
    }
    // Round-trip the final stop in both directions, including the case where
    // the previous action already left focus on this control.
    let remaining = Math.abs(steps) + 2;
    /// Schedule the next Tab operation after the runtime processes the previous one.
    const tab = () => {
      const reverse = remaining > 2 ? steps < 0 : remaining === (space ? 1 : 2);
      integrationKeyPress(canvas, 'Tab', 'Tab', false, reverse);
      if (--remaining) integrationFrame(tab);
      else settled();
    };
    tab();
  });
}

/// Fail an outstanding number edit and release any held modifier.
export function mmltkIntegrationCancelNumberEdit() {
  integrationDriver?.numberEdit?.complete(false);
}

/// Validate replacement text and selection length before scheduling a numeric edit.
export function mmltkIntegrationReplaceNumber(x, y, value, selectionLength, completed, tabDirection = 0) {
  if (typeof value !== 'string' || !Number.isInteger(selectionLength) || selectionLength < 0) return 0;
  const complete = typeof completed === 'function'
    ? integrationCompletion(success => completed(success === true)) : undefined;
  const finish = complete
    ? success => integrationFrame(() => integrationFrame(() => complete(success))) : undefined;
  return integrationNumberEdit(x, y, value, selectionLength, finish, tabDirection);
}

/// Use the ordinary paste shortcut on a measured numeric editor.
export function mmltkIntegrationPasteNumber(x, y, completed) {
  return integrationNumberEdit(x, y, undefined, 0, completed);
}

/// Replace any pending edit, focus the target and deliver keyboard input across frames.
function integrationNumberEdit(x, y, value, selectionLength, completed, tabDirection = 0) {
  if (!integrationDriver || !Number.isFinite(x) || !Number.isFinite(y)) {
    completed?.(false);
    return 0;
  }
  const canvas = document.querySelector('canvas');
  if (!canvas) {
    completed?.(false);
    return 0;
  }
  mmltkIntegrationCancelNumberEdit();
  const owner = integrationDriver;
  const paste = value === undefined;
  const event = paste ? 'integration.number_paste' : 'integration.number_replace';
  let pending = true;
  /// Release Control and notify the caller once, treating release errors as failure.
  const editing = {controlDown: false, complete(success) {
    if (!pending) return;
    pending = false;
    if (owner.numberEdit === editing) owner.numberEdit = undefined;
    if (editing.controlDown) {
      editing.controlDown = false;
      try { integrationKey(canvas, 'keyup', 'Control', 'ControlLeft', false, false); }
      catch (error) {
        success = false;
        if (integrationState) report({event: 'integration.failure', detail: `number modifier release: ${error}`});
      }
    }
    completed?.(success);
  }};
  owner.numberEdit = editing;
  /// Check that this numeric edit still owns the active driver slot.
  const current = () => integrationDriver === owner && owner.numberEdit === editing;
  /// Ignore retired edit callbacks and report exceptions as unsuccessful delivery.
  const run = callback => () => {
    if (!current()) return;
    try { callback(); }
    catch (error) {
      editing.complete(false);
      if (integrationState) report({event: 'integration.failure', detail: `number input delivery: ${error}`});
    }
  };
  /// Schedule a guarded numeric editing step for the next animation frame.
  const frame = callback => integrationFrame(run(callback));
  /// Dispatch an editor key while tracking whether Control needs release.
  const key = (type, name, code, control) => {
    const result = integrationKey(canvas, type, name, code, control, false);
    if (name === 'Control') editing.controlDown = type === 'keydown';
    return result;
  };
  const rect = canvas.getBoundingClientRect();
  /// Report key delivery, page visibility and canvas focus for the edit stage.
  const observeKeyStage = (stage, result) => { if (integrationState) report({
    event: 'integration.number_key_stage',
    control: stage,
    detail: document.visibilityState,
    a: String(result),
    b: String(document.hasFocus()),
    c: String(document.activeElement === canvas),
    d: value ?? 'clipboard',
  }); };
  if (integrationState) report({
    event,
    control: '',
    detail: 'scheduled',
    a: String(x),
    b: String(y),
    c: value ?? 'clipboard',
    d: String(document.activeElement === canvas),
  });
  integrationMicrotask(run(() => {
    const pointerEvents = [
      integrationPointer(rect, x, y, 'pointermove', 0),
      integrationPointer(rect, x, y, 'pointerdown', 1),
    ];
    if (tabDirection) {
      // Focus the measured neighbor on press. Releasing outside keeps a
      // checkbox's value intact and leaves the pointer clear of both controls.
      pointerEvents.push(integrationPointer(rect, -1, y, 'pointermove', 1));
    }
    pointerEvents.push(integrationPointer(rect, tabDirection ? -1 : x, y, 'pointerup', 0));
    const pointerResult = pointerEvents.reduce(
      (total, event) => total + Number(canvas.dispatchEvent(event)) + Number(event.defaultPrevented),
      0,
    );
    if (integrationState) report({
      event,
      control: '',
      detail: 'focused',
      a: String(pointerResult),
      b: String(document.activeElement === canvas),
      c: '0',
      d: '0',
    });
    observeKeyStage('awaiting-control-down', pointerResult);
    /// Select the existing numeric text and issue replacement or paste input.
    const selectAndType = () => {
      let keyResult = key('keydown', 'Control', 'ControlLeft', true);
      observeKeyStage('control-down', keyResult);
      frame(() => {
        keyResult += key('keydown', 'a', 'KeyA', true);
        keyResult += key('keyup', 'a', 'KeyA', true);
        observeKeyStage('select-all', keyResult);
        frame(() => {
          keyResult += key('keyup', 'Control', 'ControlLeft', false);
          observeKeyStage('control-up', keyResult);
          let characterIndex = 0;
          /// Commit the typed value with Enter after controlled input updates.
          const enter = () => {
            if (paste) {
              keyResult += key('keydown', 'Control', 'ControlLeft', true);
              keyResult += key('keydown', 'v', 'KeyV', true);
              keyResult += key('keyup', 'v', 'KeyV', true);
              keyResult += key('keyup', 'Control', 'ControlLeft', false);
            } else if (value.length === 0) {
              keyResult += key('keydown', 'Backspace', 'Backspace', false);
              keyResult += key('keyup', 'Backspace', 'Backspace', false);
            } else if (characterIndex < value.length) {
              const character = value[characterIndex++];
              const code = character === '.' ? 'Period' :
                character === '-' ? 'Minus' :
                character === '+' ? 'Equal' :
                character === ' ' ? 'Space' :
                /^[a-z]$/i.test(character) ? `Key${character.toUpperCase()}` : `Digit${character}`;
              keyResult += key('keydown', character, code, false);
              keyResult += key('keyup', character, code, false);
              // Iced rebuilds controlled input values between render frames.
              if (characterIndex < value.length) {
                frame(enter);
                return;
              }
            }
            if (integrationState) report({
              event,
              control: '',
              detail: paste ? 'delivered' : 'keyboard',
              a: String(keyResult),
              b: String(document.activeElement === canvas),
              c: value ?? 'clipboard',
              d: String(selectionLength),
            });
            if (tabDirection) {
              frame(() => {
                integrationKeyPress(canvas, 'Enter', 'Enter');
                editing.complete(true);
              });
            } else {
              editing.complete(true);
            }
          };
          frame(enter);
        });
      });
    };
    if (tabDirection) {
      frame(() => {
        integrationKeyPress(canvas, 'Tab', 'Tab', false, tabDirection < 0);
        frame(selectAndType);
      });
    } else {
      frame(selectAndType);
    }
  }));
  return 1;
}

/// Send pointer-up at the saved stroke endpoint and clear the held drag.
export function mmltkIntegrationAnnotationRelease() {
  const end=integrationDriver.integrationAnnotationPointerEnd;
  if(end){end.canvas.dispatchEvent(integrationPointer(end.rect,end.x,end.y,'pointerup',0));integrationDriver.integrationAnnotationPointerEnd=null;}
}
/// Interpolate one to 256 moves between normalized endpoints in a positive CSS rectangle.
export function mmltkIntegrationAnnotationPointer(x, y, width, height, startX, startY, endX, endY, hold, steps = 1) {
  const canvas = document.querySelector('canvas');
  if (!canvas || ![x, y, width, height, startX, startY, endX, endY].every(Number.isFinite)
      || width <= 0 || height <= 0 || !Number.isInteger(steps) || steps < 1 || steps > 256) return 0;
  const rect = canvas.getBoundingClientRect();
  const x0 = x + width * startX;
  const y0 = y + height * startY;
  const x1 = x + width * endX;
  const y1 = y + height * endY;
  integrationMicrotask(() => {
    canvas.dispatchEvent(integrationPointer(rect, x0, y0, 'pointermove', 0));
    canvas.dispatchEvent(integrationPointer(rect, x0, y0, 'pointerdown', 1));
    for (let step = 1; step <= steps; ++step) {
      const fraction = step / steps;
      canvas.dispatchEvent(integrationPointer(rect, x0 + (x1 - x0) * fraction, y0 + (y1 - y0) * fraction, 'pointermove', 1));
    }
    if(hold) integrationDriver.integrationAnnotationPointerEnd={canvas,rect,x:x1,y:y1};
    else canvas.dispatchEvent(integrationPointer(rect, x1, y1, 'pointerup', 0));
  });
  return 1;
}

/// Queue window closure after two animation frames without waiting for actual termination.
export function mmltkIntegrationWindowClose() {
  integrationMicrotask(() => integrationFrame(() => integrationFrame(() => window.close())));
  return 1;
}

/// Dispatch replacement text, arrow keys or wheel input for the confidence field.
export function mmltkIntegrationConfidenceInput(x, y, action, value, completed) {
  const completion = completed;
  completed = integrationCompletion(success => completion(success === true));
  /// Allow two presentation opportunities before returning confidence input success.
  const finish = success => integrationFrame(() => integrationFrame(() => completed(success)));
  if (action === 0) return integrationNumberEdit(x, y, value, 32, finish);
  const canvas = document.querySelector('canvas');
  if (!integrationDriver || !canvas) return 0;
  integrationMicrotask(() => {
    if (action === 3) {
      finish(mmltkIntegrationWheel(x, y, -96, false, true) === 1);
    } else {
      const key = action === 1 ? 'ArrowUp' : 'ArrowDown';
      integrationKey(canvas, 'keydown', key, key, false, false);
      integrationKey(canvas, 'keyup', key, key, false, false);
      finish(true);
    }
  });
  return 1;
}

/// Copy borrowed measurements and sample the current dataset layout after presentation,
/// invalidating replaced requests.
export function mmltkIntegrationDatasetPixels(key, bounds, dividers, tracks, colors, scale, labelIds, labels, callback, scope = 0, custody = 0, budget = 180) {
  if (!integrationState || !integrationDriver) return;
  const owner = integrationState, geometry = canvasGeometry();
  if (owner.datasetPixels?.custody === 2) owner.datasetPixels.stimulate();
  owner.datasetPixels?.finish('invalidated');
  const originalScratch = owner.canvasScratch, originalContext = owner.canvasContext, originalReports = owner.datasetPixelReports;
  const request = {scope, custody, key, geometry, snapshots: 0, reads: 0, reports: 0, done: false, stimulus: false};
  /// Report capture ownership and operation counts for the active custody case.
  const evidence = (phase, facts = {}) => {
    if (custody) report({event: 'integration.dataset_custody', control: 'dataset.presentation',
      detail: phase, scope, case: custody, key, snapshots: request.snapshots,
      reads: request.reads, reports: request.reports, stimulus: request.stimulus,
      owner: owner.datasetOwner, ...facts});
  };
  request.notify = integrationCompletion(callback);
  const complete = integrationCompletion(outcome => {
    request.done = true;
    if (owner.datasetPixels === request) owner.datasetPixels = undefined;
    evidence(outcome);
    request.outcome = outcome;
    if (![2, 4, 5].includes(custody)) request.notify(outcome, 0, 0);
  });
  request.finish = complete;
  /// Mark the expected custody change and record its supplied facts.
  request.stimulate = facts => { request.stimulus = true; evidence('stimulus', facts); };
  request.transition = evidence;
  request.owner = owner;
  owner.datasetPixels = request;
  evidence('admitted');
  /// Count emitted reports by request and owner, attaching custody identity when enabled.
  const emit = record => {
    ++request.reports;
    ++integrationState.datasetPixelReports;
    if (custody) { record.custody_scope = scope; record.custody_case = custody; }
    report(record);
  };
  // Bindgen slices borrow Wasm memory only until this call returns.
  bounds = Array.from(bounds);
  dividers = Array.from(dividers);
  tracks = Array.from(tracks);
  colors = Array.from(colors);
  labels = Array.from(labels);
  /// Notify deferred cases after recording whether scratch storage and reporting stayed isolated.
  const drained = () => {
    if (![2, 4, 5].includes(custody)) return;
    const current = integrationState;
    evidence('drained', {current_owner: current?.datasetOwner ?? 0,
      scratch_empty: !current?.canvasScratch && !current?.canvasContext,
      owner_reports: current?.datasetPixelReports ?? 0,
      restored: sameGeometry(geometry, canvasGeometry()),
      scratch_unchanged: current?.canvasScratch === originalScratch && current?.canvasContext === originalContext,
      reports_unchanged: current?.datasetPixelReports === originalReports});
    request.notify(request.outcome, 0, 0);
  };
  integrationFrame(() => integrationFrame(() => {
    try {
      const ownerCurrent = integrationState === owner;
      const geometryCurrent = sameGeometry(geometry, canvasGeometry());
      if ([2, 4, 5].includes(custody)) evidence('deferred', {
        current_owner: integrationState?.datasetOwner ?? 0,
        owner_current: ownerCurrent, geometry_current: geometryCurrent,
        request_current: owner.datasetPixels === request,
        current_scope: integrationState?.datasetPixels?.scope ?? 0,
        current_key: integrationState?.datasetPixels?.key ?? 0,
        original_width: geometry.css[2], current_width: canvasGeometry().css?.[2] ?? 0});
      if (request.done || !ownerCurrent || owner.datasetPixels !== request || !geometryCurrent) {
        complete('invalidated'); return;
      }
      const canvas = geometry.canvas;
      const rect = canvas.getBoundingClientRect();
      const sx = canvas.width / rect.width, sy = canvas.height / rect.height;
      const context = canvasSnapshot(canvas);
      ++request.snapshots;
      /// Read a measured dataset rectangle in backing pixels from the captured canvas.
      const read = bounds => {
        const x = Math.ceil(bounds[0] * sx), y = Math.ceil(bounds[1] * sy);
        const width = Math.floor(bounds[2] * sx), height = Math.floor(bounds[3] * sy);
        if (width <= 0 || height <= 0 || x < 0 || y < 0 || x + width > canvas.width || y + height > canvas.height)
          throw new Error('component outside rendered canvas');
        ++request.reads;
        return {x, y, width, height, pixels: context.getImageData(x, y, width, height).data};
      };
      const textProbe = key >= 2 && key <= 5 || key >= 121 && key <= 125;
      const ids = labelIds ? labelIds.split('\n') : [];
      let valid = textProbe ? ids.length > 0 && ids.length <= 9 && labels.length === ids.length * 5 : dividers.length === 8;
      if (textProbe) for (let index = 0; index < ids.length; ++index) {
        const rect = labels.slice(index * 5, index * 5 + 5);
        const {width, height, pixels} = read(rect);
        // Clipped transition frames only expose a fragment. Only a complete
        // label supplies first/last line evidence for the native audit.
        const line = Math.min(height, Math.floor(rect[4] * sy));
        /// Measure the brightness range across a band of label rows.
        const contrast = (first, last) => {
          let minimum = 255, maximum = 0;
          for (let offset = first * width * 4; offset < last * width * 4; offset += 4) {
            const luminance = (pixels[offset] + pixels[offset + 1] + pixels[offset + 2]) / 3;
            minimum = Math.min(minimum, luminance); maximum = Math.max(maximum, luminance);
          }
          return maximum - minimum;
        };
        const ink = line > 0 ? Math.min(contrast(0, line), contrast(height-line, height)) : contrast(0, height);
        const matched = ink >= 20;
        valid &&= matched;
        emit({event: 'integration.dataset_label_pixels', control: ids[index], detail: 'drawn-label-canvas',
          a: String(key), b: String(width * height), c: String(ink), d: String(Number(matched)), line});
      }
      if (key >= 200) {
        // Failure details live in Status; their former inline area collapses.
        // Both surrounding dividers still require actual pixel evidence below.
        const empty = key < 236 && (key - 200) % 9 === 6;
        if (empty && (bounds.length !== 4 || !bounds.every(Number.isFinite) || bounds[2] <= 0 || bounds[3] !== 0))
          throw new Error('removed failure component retained layout');
        const area = empty ? {width: Math.floor(bounds[2] * sx), height: 0, pixels: []} : read(bounds);
        const {width, height, pixels} = area;
        let minimum = 255, maximum = 0;
        for (let i = 0; i < pixels.length; i += 4) {
          const luminance = (pixels[i] + pixels[i + 1] + pixels[i + 2]) / 3;
          minimum = Math.min(minimum, luminance); maximum = Math.max(maximum, luminance);
        }
        valid &&= empty || maximum - minimum >= 20;
        const stage = (key - 200) % 9;
        if (tracks.length !== (stage < 4 ? 12 : 0)) throw new Error('unexpected progress track inventory');
        const bars = [];
        if (tracks.length) {
          const card = colors.slice(4, 7), fill = colors.slice(7, 10), track = colors.slice(10, 13);
          if (colors.length !== 13 || !colors.every(Number.isFinite) ||
              !fill.some((value, i) => Math.abs(value - track[i]) * 255 > 6)) throw new Error('indistinguishable progress roles');
          for (let index = 0; index < 3; ++index) {
            const [x, y, w, h] = tracks.slice(index * 4, index * 4 + 4);
            const left = Math.ceil(x * sx) - area.x, right = Math.floor((x+w) * sx) - area.x;
            const row = Math.floor((y + h/2) * sy) - area.y;
            if (![x, y, w, h].every(Number.isFinite) || h <= 0 || left < 0 || right > width || row < 0 || row >= height || right - left <= 4)
              throw new Error('progress track outside rendered area');
            const target = stage >= 2 ? 1 : index === 0 ? null : 2345/9876;
            const edge = (x + w * target) * sx - area.x;
            let filled = 0, checked = 0;
            // Sample the measured centerline in the same readback as the
            // caption. Skip rounded endcaps and the fractional coverage pixel.
            const radius = Math.ceil(h * sy / 2);
            for (let column = left + radius; column < right - radius; ++column) {
              const at = (row * width + column) * 4;
              if (Math.abs(column + .5 - edge) < 1) continue;
              const expected = target === null ? card : column + .5 < edge ? fill : track;
              if (!expected.every((value, channel) => Math.abs(value * 255 - pixels[at + channel]) <= 3) || pixels[at+3] !== 255)
                throw new Error('progress centerline does not match the fixture');
              ++checked;
              if (expected === fill) ++filled;
            }
            if (checked === 0 || (target > 0 && !filled) || (target !== 1 && filled === checked)) throw new Error('incomplete progress samples');
            bars.push({checked, filled, width: right - left, radius, blank: target === null});
          }
        }
        emit({event: 'integration.dataset_pixels', control: 'dataset.presentation', detail: empty ? 'empty-component' : 'component-canvas',
          a: String(key), b: String(width), c: String(height), d: String(empty ? 0 : maximum - minimum), bars});
      }
      for (let index = 0; index < dividers.length; index += 4) {
        const rectangle = Array.from(dividers.slice(index, index + 4));
        const {y: origin, width, height, pixels} = read(rectangle);
        const center = (rectangle[1] + rectangle[3] / 2) * sy - origin;
        const thickness = sy * scale; // The horizontal rule is one logical CSS pixel.
        const background = colors.slice(4, 7).map(value => value * 255);
        const delta = colors.slice(0, 3).map((value, i) => (value * 255 - background[i]) * colors[3]);
        const norm = delta.reduce((sum, value) => sum + value * value, 0);
        if (norm < 1) throw new Error('indistinguishable divider outline');
        /// Project a sampled color onto the track-to-fill color difference.
        const coverage = (x, y) => {
          const offset = (y * width + x) * 4;
          return delta.reduce((sum, value, i) => sum + value * (pixels[offset + i] - background[i]), 0) / norm;
        };
        const centerX = Math.floor(width / 2);
        let stroke = 0, moment = 0, strongest = 0, peak = -Infinity, gap = 0;
        for (let y = 0; y < height; ++y) {
          const alpha = coverage(centerX, y);
          stroke += Math.max(0, alpha);
          moment += (y + .5) * Math.max(0, alpha);
          if (alpha > peak) { peak = alpha; strongest = y; }
          if (y + 1 <= center - thickness || y >= center + thickness) gap = Math.max(gap, Math.abs(alpha));
        }
        let first = width, last = -1;
        for (let x = 0; x < width; ++x) if (coverage(x, strongest) > 0.25) { first = Math.min(first, x); last = x; }
        const span = last - first + 1;
        const matched = Math.abs(span - width) <= 2 && Math.abs(first - (width - span) / 2) <= 1.5 &&
          Math.abs(stroke - thickness) <= .65 && gap <= .12 && stroke > 0 && Math.abs(moment / stroke - center) <= .65;
        valid &&= matched;
        emit({event: 'integration.dataset_divider_pixels', control: index === 0 ? 'train.dataset.benchmark_divider' : 'train.dataset.dimensions_divider',
          detail: 'card-outline-canvas', a: String(key), b: String(width), c: String(span), d: String(stroke),
          scale: thickness, center, centroid: moment / stroke, gap, matched});
      }
      complete(valid ? 'observed' : 'failed');
    } catch (error) {
      emit({event: 'integration.failure', control: 'dataset.presentation', detail: String(error),
        a: String(key), b: '0', c: '0', d: '0'});
      complete('failed');
    } finally {
      if (custody === 4) {
        mmltkIntegrationRestoreCanvasSize();
        /// Await restored canvas geometry within the remaining frame budget or report failure.
        const restored = () => {
          if (!sameGeometry(geometry, canvasGeometry())) {
            if (--budget <= 0) { request.notify('failed', 0, 0); return; }
            integrationFrame(restored); return;
          }
          evidence('restored', {original_width: geometry.css[2], current_width: canvasGeometry().css[2]});
          drained();
        };
        integrationFrame(restored);
      } else drained();
    }

  }));
}

/// Invalidate the active dataset capture only if its scope matches.
export function mmltkIntegrationDatasetRetire(scope) {
  const request = integrationState?.datasetPixels;
  if (request?.scope === scope) request.finish('invalidated');
}

// Bounded packaged acceptance stimuli act only on probe custody and temporary
// canvas styling. Native control generations and application input stay intact.
/// Exercise capture retirement, replacement or temporary canvas resizing on the designated request.
export function mmltkIntegrationDatasetCustody(action) {
  const request = integrationState?.datasetPixels;
  if (!integrationDriver || !request || request.custody !== action) return;
  if (action === 1) request.stimulate();
  else if (action === 4) {
    const original = request.geometry;
    const changed = mmltkIntegrationCanvasSize(original.css[2] + 1, original.css[3]);
    if (changed && !sameGeometry(original, canvasGeometry())) {
      request.stimulate({original_width: original.css[2], current_width: canvasGeometry().css[2]});
    } else request.finish('failed');
  } else if (action === 5) {
    request.stimulate();
    // Transfer only the deferred notification's reset cleanup. The capture
    // itself remains with its original owner and is retired by initialization.
    request.owner.completions.delete(request.notify);
    mmltkIntegrationInitialize(false);
    mmltkIntegrationInitialize(true);
    request.notify = integrationCompletion(request.notify);
    request.transition('replaced', {current_owner: integrationState.datasetOwner,
      scratch_empty: !integrationState.canvasScratch && !integrationState.canvasContext,
      owner_reports: integrationState.datasetPixelReports});
  }
}

/// Dispatch dataset gestures, wheel events or text input and acknowledge completion.
export function mmltkIntegrationDatasetInput(action, bounds, value, callback) {
  if (!integrationState || !integrationDriver) return;
  const complete = integrationCompletion(result => callback(result === true));
  const canvas = document.querySelector('canvas'), rect = canvas.getBoundingClientRect();
  const [x, y, width, height] = bounds;
  /// Place a mouse event at the requested canvas-relative point.
  const pointer = (px, py, type, buttons) => canvas.dispatchEvent(integrationPointer(rect, px, py, type, buttons));
  /// Complete dataset input after two rendering opportunities.
  const finish = () => integrationFrame(() => integrationFrame(() => complete(true)));
  integrationMicrotask(() => {
    if (action === 0) {
      pointer(x + width - 5, y + height / 2, 'pointermove', 0);
      pointer(x + width - 5, y + height / 2, 'pointerdown', 1);
      let step = 0;
      /// Move left in four frames before releasing the held pointer.
      const drag = () => {
        ++step;
        pointer(x + 5 + (width - 10) * (1 - step / 4), y + height / 2, 'pointermove', 1);
        if (step < 4) integrationFrame(drag);
        else { pointer(x + 5, y + height / 2, 'pointerup', 0); finish(); }
      };
      integrationFrame(drag);
    } else if (action === 1) {
      integrationKey(canvas, 'keydown', 'x', 'KeyX', false, false);
      integrationKey(canvas, 'keyup', 'x', 'KeyX', false, false);
      finish();
    } else if (action === 2 || action === 3) {
      pointer(x + width / 2, y + height / 2, action === 2 ? 'pointerdown' : 'pointerup', action === 2 ? 1 : 0);
      finish();
    } else if (action === 4) {
      canvas.dispatchEvent(new WheelEvent('wheel', {bubbles: true, cancelable: true,
        clientX: rect.left + x + width / 2, clientY: rect.top + y + height / 2,
        deltaY: Number(value), deltaX: 0,
        deltaMode: WheelEvent.DOM_DELTA_PIXEL}));
      finish();
    } else if (action === 5) {
      integrationNumberEdit(x + width / 2, y + height / 2, value, value.length, complete);
    } else complete(false);
  });
}

/// Invalidate outstanding status checks and restore the browser environment.
export function mmltkIntegrationStatusRestore() {
  integrationState?.statusPending?.('invalidated');
  restoreStatusFixture(integrationState);
}
/// Undo status environment and canvas size overrides.
function restoreStatusFixture(owner) {
  restoreStatusEnvironment(owner);
  mmltkIntegrationRestoreCanvasSize();
}
/// Cancel the status timer and restore document state, reporting restoration errors.
function restoreStatusEnvironment(owner) {
  if (!owner?.statusEnvironment) return;
  if (owner.statusTimer !== undefined) { clearTimeout(owner.statusTimer); owner.statusTimer = undefined; }
  try { document.mmltkStatusEnvironment(0); owner.statusEnvironment = false; }
  catch (error) { report({event:'integration.failure',control:'navigation.status',detail:`Status environment restoration: ${error}`}); }
}

// Status probes use the composed canvas and real input dispatch. The retained
// state is bounded to three fixed controls, one focused draw and one current
// exercise, and disappears with the existing acceptance owner.
/// Retain measured status controls and the focused draw, waking any matching paint wait.
export function mmltkIntegrationStatusDraw(control, facts) {
  if (!integrationState || !integrationDriver) return;
  const owner = integrationState;
  const fixed = ['navigation.status', 'navigation.settings', 'status.close'].includes(control);
  const draw = fixed || facts[12] === 1 ? {control, facts:Float64Array.from(facts), input:owner.statusInput} : undefined;
  if (facts[12] === 1) owner.statusFocusedDraw = draw;
  else if (owner.statusFocusedDraw?.control === control) owner.statusFocusedDraw = undefined;
  if (fixed) {
    owner.statusDraw ??= new Map();
    owner.statusDraw.set(control, draw);
  }
  if (control === 'navigation.status') integrationState.statusDrawCount = (integrationState.statusDrawCount ?? 0) + 1;
  if (owner.statusPaintWait?.control === control) owner.statusPaintWait.drawn();
}

/// Exercise one measured status stage, restoring temporary overrides on failure.
export function mmltkIntegrationStatusExercise(stage, measured, focused, callback) {
  const owner = integrationState;
  let active = true, semanticObserver, semanticMutations = 0, paintWait;
  const finish = integrationCompletion(outcome => {
    active = false;
    semanticObserver?.disconnect();
    if (owner) {
      owner.statusPending = undefined;
      if (owner.statusPaintWait === paintWait) owner.statusPaintWait = undefined;
    }
    if (outcome !== 'observed') restoreStatusFixture(owner);
    callback(outcome === 'observed');
  });
  if (!owner || !integrationDriver || measured.length !== 116 || !Array.from(measured).every(Number.isFinite)) { finish('failed'); return; }
  owner.statusPending = finish;
  const canvas = document.querySelector('canvas');
  if (!canvas) { finish('failed'); return; }
  const bounds = Array.from({length: 29}, (_, index) => Array.from(measured.slice(index * 4, index * 4 + 4)));
  const [trigger, settings, panel, detail, close, run, tabs, modal, settingsClose, themeToggle, live] = bounds;
  const remote = bounds.slice(11,16);
  const [reset, resetConfirm, dialog, dialogStop, browse, firstCopy, firstDismiss, lastCopy, lastDismiss, resetCancel, scroll, info, lineBox] = bounds.slice(16);
  const scale = owner.primaryScale, css = canvas.getBoundingClientRect();
  if (!(scale > 0 && Number.isFinite(scale) && css.width > 0 && css.height > 0 && Number.isFinite(css.width) && Number.isFinite(css.height)) || bounds.some(r => r[2] < 0 || r[3] < 0) || [trigger,settings].some(r => r[2] === 0 || r[3] === 0)) { finish('failed'); return; }
  /// Convert fractional widget coordinates to scaled canvas CSS positions.
  const point = (r, fx = .5, fy = .5) => [(r[0] + r[2] * fx) * scale, (r[1] + r[3] * fy) * scale];
  /// Move the mouse over the chosen part of a status control.
  const move = (r, fx, fy) => { const [x,y] = point(r,fx,fy); canvas.dispatchEvent(integrationPointer(css,x,y,'pointermove',0)); };
  /// Queue a click only for a positive rectangle centered within the canvas.
  const click = r => {
    const [x,y] = point(r);
    return r[2]>0 && r[3]>0 && x>=0 && y>=0 && x<css.width && y<css.height && mmltkIntegrationClick(x,y)>0;
  };
  /// Dispatch and report a status keyboard shortcut with optional modifiers.
  const key = (name, shift = false, control = false) => {
    const code = name === ' ' ? 'Space' : /^[a-z]$/i.test(name) ? `Key${name.toUpperCase()}` : name;
    integrationKeyPress(canvas, name, code, control, shift);
    report({event:'integration.status.key',control:'status.panel',detail:name,
      a:String(Number(control)),b:String(Number(shift)),c:code});
  };
  /// Send a primary touch press and release at the target center.
  const touch = r => { const [x,y] = point(r); for (const type of ['pointerdown','pointerup']) canvas.dispatchEvent(new PointerEvent(type, {bubbles:true,cancelable:true,pointerId:77,pointerType:'touch',isPrimary:true,clientX:css.left+x,clientY:css.top+y,button:0,buttons:type === 'pointerdown' ? 1 : 0})); };
  const outside = [2, Math.max(70, css.height / scale - 20), 2, 2];
  /// Check whether the measured popup has positive width and height.
  const opened = () => panel[2] > 0 && panel[3] > 0;
  /// Throw the supplied failure reason when a status expectation is unmet.
  const assert = (condition, reason) => { if (!condition) throw new Error(reason); };
  /// Record the failed status stage, restore the environment and notify the caller.
  const failed = error => {
    report({event:'integration.failure',control:'status.panel',detail:`Status stage ${stage}: ${error}`});
    restoreStatusFixture(owner); finish('failed');
  };
  /// Guard deferred status work against owner replacement and callback exceptions.
  const frame = callback => integrationFrame(() => { if (!active) return; if (integrationState !== owner) { finish('invalidated'); return; } try { callback(); } catch(error) { failed(error); } });
  /// Wait two frames and verify unchanged semantics before completing the interaction.
  const after = () => frame(() => frame(() => {
    if (semanticObserver) assert(semanticMutations + semanticObserver.takeRecords().length === 0, 'unchanged Status rebuilt semantic content');
    finish('observed');
  }));
  /// Validate accessible control order, notice descriptions and popup eligibility against the layout.
  const semanticControls = () => {
    const root = document.getElementById('status.accessibility');
    assert(root?.firstElementChild?.getAttribute('data-iced-control') === 'navigation.status' &&
      root.firstElementChild.getAttribute('aria-expanded') === String(opened()), 'Status semantic trigger does not match the canvas');
    const ids = Array.from(root.children, node => node.getAttribute('data-iced-control'));
    if (opened()) {
      assert(ids[1] === 'status.close' && ids.length >= 5 && (ids.length - 2) % 3 === 0, 'Status semantic controls do not match the popup');
      for (let i = 2; i < ids.length; i += 3) {
        const row = /^status\.(\d+)\.copy$/.exec(ids[i])?.[1];
        assert(row && ids[i+1] === `status.${row}.detail` && ids[i+2] === `status.${row}.dismiss`, 'Status semantic row traversal order');
        const description = root.children[i].getAttribute('aria-description');
        assert(description && root.children[i+1].getAttribute('aria-description') === description &&
          root.children[i+2].getAttribute('aria-description') === description, 'Status row controls describe different notices');
      }
    } else {
      const page = modal[2] === 0 && resetConfirm[2] === 0 && dialog[2] === 0;
      assert(ids.length === (page ? 3 : 1) && (!page || (ids[1] === 'navigation.system_info' && ids[2] === 'navigation.settings')),
        'semantic System Info and Settings eligibility does not match the foreground');
    }
    return root;
  };
  /// Check full notice descriptions and stable accessibility nodes during interaction.
  const semantics = state => {
    const root = semanticControls();
    const nodes = new Map(Array.from(root.children, node => [node.getAttribute('data-iced-control'), node]));
    for (const [id,node] of nodes) {
      if (!id.endsWith('.detail')) continue;
      const description = node.getAttribute('aria-description');
      assert(description?.startsWith('Train · Error\nOperation failed\n\nCUDA out of memory: first line\n') &&
        description.includes('\nAllocation 40: CUDA memory\n') && description.endsWith('\nCUDA allocation failed: last line'),
        'Status description omitted the source, severity or training failure detail');
    }
    if (state.semanticNodes) {
      assert(nodes.size === state.semanticNodes.size && Array.from(nodes).every(([id,node]) => state.semanticNodes.get(id) === node), 'unchanged Status replaced semantic nodes');
    } else { state.semanticNodes = nodes; }
    // Observe the ordinary hover/scroll/focus updates, retaining the accumulated
    // records until the same accepted session's two-frame completion.
    semanticObserver = new MutationObserver(records => { semanticMutations += records.length; });
    semanticObserver.observe(root, {subtree:true, attributes:true, childList:true, characterData:true});
  };
  /// Read the measured status area using the renderer's rounded physical edges.
  const pixels = r => {
    const sx = scale * canvas.width / css.width, sy = scale * canvas.height / css.height;
    // Iced snaps both physical edges of the quad to the nearest pixel. Rounding
    // outward includes the masthead above a button centered at a half pixel.
    const x = Math.max(0, Math.round(r[0]*sx)), y = Math.max(0,Math.round(r[1]*sy));
    const right = Math.min(canvas.width,Math.round((r[0]+r[2])*sx)), bottom = Math.min(canvas.height,Math.round((r[1]+r[3])*sy));
    assert(right > x && bottom > y, 'Status probe is outside the composed canvas');
    return canvasSnapshot(canvas).getImageData(x,y,right-x,bottom-y);
  };
  /// Validate header fill and icon pixels for the expected health and layout.
  const header = (healthy = false, compact = false) => {
    const facts = owner.statusDraw?.get('navigation.status')?.facts;
    assert(facts && trigger.every((value, index) => Math.abs(value-facts[index]) < .01) &&
      facts[5] === Number(!healthy) && (healthy ? facts[11] === 0 : facts[11] > 0),
      'Status draw disagrees with the mounted state or alert border');
    const [x, y, width, height] = trigger;
    assert(x >= 0 && y >= 0 && x + width <= info[0] && info[0] + info[2] <= settings[0] + .5 &&
      settings[0] + settings[2] <= css.width/scale+.5 && y + height <= css.height/scale &&
      [info,settings].every(box => box[2] > 0 && Math.abs(box[1]-y) < .5 && Math.abs(box[3]-height) < .5),
      'Status, System Info and Settings must align without overlap or clipping');
    const image = pixels(trigger);
    /// Read a three-channel color from the captured header facts.
    const rgb = index => Array.from(facts.slice(index,index+3), value => value*255);
    const expectedFill = rgb(8), border = rgb(13), foreground = rgb(16), success = rgb(19);
    const sx = image.width / width, sy = image.height / height;
    /// Fetch a local RGB sample from the status header raster.
    const at = (x,y) => {
      const i = (Math.floor(y*sy)*image.width+Math.floor(x*sx))*4;
      return image.data.subarray(i,i+3);
    };
    const inside = facts[11] + 2/Math.min(sx,sy);
    assert(inside * 2 < Math.min(width,height), 'Status has no interior');
    const fill = at(inside,height/2);
    assert(fill.every((channel,index) => Math.abs(channel-expectedFill[index]) <= 12), 'Status fill pixels');
    const edge = at(width/2, healthy ? .5/sy : facts[11]/2);
    const expectedEdge = healthy ? expectedFill : border;
    assert(edge.every((channel,index)=>Math.abs(channel-expectedEdge[index])<=12) &&
      (healthy || rgbDistance(edge,fill)>12), `Status rendered border ${edge} expected ${expectedEdge} over ${fill}`);
    let warning=0, text=0, ok=0, misplaced=0;
    for(let y=0;y<image.height;y++) for(let x=0;x<image.width;x++) {
      const i=(y*image.width+x)*4;
      const pixel=image.data.subarray(i,i+3);
      if(rgbDistance(pixel,success)<40 && rgbDistance(pixel,expectedFill)>40) {
        ok++;
        if(x>=image.width*.5) misplaced++;
      }
      // The custom warning glyph has its own yellow triangle and dark exclamation.
      if(pixel[0]>220 && pixel[1]>165 && pixel[1]<235 && pixel[2]<100) warning++;
      if (compact ? rgbDistance(pixel, foreground)<40 && rgbDistance(pixel, expectedFill)>40 :
          pixel[0]<80 && pixel[1]<75 && pixel[2]<65 && x>image.width*.2 && x<image.width*.5) text++;
    }
    if (healthy) assert(ok>3 && misplaced===0 && warning===0, 'healthy Status must show the success indicator before its label');
    else if (compact) assert(text>8 && warning===0, 'compact Status notice text pixels');
    else assert(warning>8 && text>2,`Status warning triangle/exclamation pixels (${warning}/${text})`);
    report({event:healthy ? 'integration.status.healthy' : 'integration.status.header',
      control:'navigation.status',detail:facts[4] ? 'dark' : 'light',compact,
      a:String(width),b:String(settings[2]),c:String(healthy ? ok : warning),d:String(healthy ? misplaced : text),
      trigger, settings, info});
    return Array.from(fill);
  };
  /// Check the expected focus outline against the composited control.
  const focusPixels = control => {
    const drawn = owner.statusFocusedDraw;
    assert(drawn?.control === focused && control.every((value,index)=>Math.abs(value-drawn.facts[index])<.01),
      'Status focused draw no longer matches the measured control');
    const ring = Array.from(drawn.facts.slice(22,26)), stroke = drawn.facts[26];
    const color = Array.from(drawn.facts.slice(27,30), value => value*255);
    assert(stroke>0 && ring[2] > control[2] && ring[3] > control[3], 'Status focus outline is missing');
    const image = pixels(ring), sx = image.width/ring[2], sy = image.height/ring[3];
    let ink=0, surface=0;
    for(let row=0; row<image.height; row++) for(let column=0; column<image.width; column++) {
      const offset=(row*image.width+column)*4;
      const distance = rgbDistance(image.data.subarray(offset,offset+3), color);
      const x=(column+.5)/sx, y=(row+.5)/sy;
      if(Math.min(x,y,ring[2]-x,ring[3]-y) <= stroke && distance < 40) ink++;
      if(x > ring[2]*.25 && x < ring[2]*.75 && y>ring[3]*.25 && y<ring[3]*.75 && distance>40) surface++;
    }
    report({event:'integration.status.focus_pixels',control:'status.panel',stage,ink,surface,ring,
      bounds:control,scale,canvas:[canvas.width,canvas.height],css:[css.width,css.height],
      focused:drawn.control,focused_bounds:Array.from(drawn.facts.slice(0,4)),
      drawn:Array.from(owner.statusDraw ?? [], ([control,{facts,input}])=>({control,bounds:Array.from(facts.slice(0,4)),focused:facts[12],input}))});
    assert(ink>10 && surface>0,'Status keyboard focus indicator is absent from the canvas');
  };
  /// Verify visible text contrast in the requested notice region.
  const textPixels = part => {
    assert(opened() && detail[2]>0 && detail[3]>0 && scroll[2]>0 && scroll[3]>0, 'Status multiline detail geometry');
    const top=Math.max(detail[1],scroll[1]), bottom=Math.min(detail[1]+detail[3],scroll[1]+scroll[3]);
    const line = part === 'first' ? 0 : part === 'middle' ? 41 : 81;
    const [x,y,width,height] = lineBox;
    assert(height>0 && width>0 && y>=top-.5 && y+height <=bottom+.5 && x>=scroll[0]-.5 &&
      x+width<=scroll[0]+scroll[2]+.5, 'named Status line is clipped');
    if(part==='first') assert(Math.abs(y-detail[1])<.5, 'first OOM line is clipped');
    if(part==='middle') assert(detail[1]<top && detail[1]+detail[3]>bottom, 'middle OOM lines did not scroll into view');
    if(part==='last') assert(Math.abs(y+height-detail[1]-detail[3])<.5,'last OOM line is clipped');
    report({event:'integration.status.detail_geometry',control:'status.panel',detail:part,
      a:String(detail[1]),b:String(detail[3]),c:String(top),d:String(bottom),scroll,lineBox});
    const image=pixels(lineBox);
    let ink=0; const base=Array.from(image.data.subarray(0,3));
    for(let i=0;i<image.data.length;i+=4) if(base.some((channel,index)=>Math.abs(channel-image.data[i+index])>50)) ink++;
    assert(ink>20,'named Status line has no composed glyph pixels');
    report({event:'integration.status.text',control:'status.panel',detail:part,a:String(ink),b:String(line),c:String(y),d:String(height),lineBox,scroll});
  };
  /// Check that popup controls remain visible above the modal backdrop.
  const modalPixels = modalBounds => {
    assert(opened() && modalBounds[2]>0 && close[2]>0,'Status modal layer geometry missing');
    // The popup overlaps the opaque backdrop; its close glyph must actually
    // survive composition, and the following real outside press must be consumed.
    const image = pixels(close), base=Array.from(image.data.subarray(0,3));
    let ink=0; for(let i=0;i<image.data.length;i+=4) if(base.some((value,j)=>Math.abs(value-image.data[i+j])>50)) ink++;
    report({event:'integration.status.modal_pixels',control:'status.panel',stage,ink,base,
      close,panel,modal:modalBounds,scale,canvas:[canvas.width,canvas.height],
      drawn:Array.from(owner.statusDraw ?? [], ([control,{facts,input}])=>({control,bounds:Array.from(facts.slice(0,4)),focused:facts[12],input}))});
    assert(ink>8,'Status panel is covered by modal backdrop');
  };
  /// Touch an exposed part of a covered control while the popup remains open.
  const touchCovered = control => {
    const [x,y,w,h] = control;
    assert(w>0 && h>0, 'underlying modal control is absent');
    // Pick an exposed part of this specific control, accounting for both
    // panel overlap and clipping at the viewport edge.
    const left=Math.max(0,x), right=Math.min(css.width/scale,x+w);
    const top=Math.max(0,y), bottom=Math.min(css.height/scale,y+h);
    const target = [
      [left,top,Math.min(right,panel[0])-left,bottom-top],
      [Math.max(left,panel[0]+panel[2]),top,right-Math.max(left,panel[0]+panel[2]),bottom-top],
      [left,top,right-left,Math.min(bottom,panel[1])-top],
      [left,Math.max(top,panel[1]+panel[3]),right-left,bottom-Math.max(top,panel[1]+panel[3])],
    ].filter(r => r[2]>0 && r[3]>0).sort((a,b)=>b[2]*b[3]-a[2]*a[3])[0];
    assert(target,'modal action is inside popup instead of outside');
    // Moving a mouse outside correctly closes a hover-opened panel before its
    // press. Touch tests outside activation while the popup is still open.
    report({event:'integration.status.outside',control:'status.panel',stage,input:'touch',target});
    touch(target);
  };
  /// Report successful input isolation for the named modal.
  const modalEvidence = name => report({event:'integration.status.modal',control:'status.panel',detail:name,a:'1',b:'1',c:'1',d:'1'});
  /// Run the requested interaction and check the corresponding visibility and focus state.
  const exercise = () => { try {
    owner.statusExercise ??= {run:run.slice(), tabs:tabs.slice(), modal:undefined, pulse:[]};
    const state=owner.statusExercise;

    // Compare semantic header eligibility with the measured page, Settings, reset
    // and file-dialog surfaces, including Status above each modal.
    if ([20,21,22,39,40,41,45,46,47,49].includes(stage)) semanticControls();
    if(stage <= 15 && stage !== 11) assert(run.every((value,index)=>Math.abs(value-state.run[index])<1) && tabs.every((value,index)=>Math.abs(value-state.tabs[index])<1), 'Status shifted Run or tabs');
    assert(info[2]>0 && info[3]>0 && info[0] >= 0 && info[0]+info[2]<=settings[0]+.5 &&
      Math.abs(info[1]-settings[1])<=.5, 'System Info is missing or overlaps Settings');
    if (stage === 0) assert(detail[3] > panel[3] && panel[1]+panel[3] <= css.height/scale &&
      scroll[1]>=panel[1] && scroll[1]+scroll[3]<=panel[1]+panel[3], 'long Status detail must scroll inside its viewport');
    if (stage === 51) {
      assert(firstCopy[1] < lastCopy[1] && (firstDismiss[0] > firstCopy[0]+firstCopy[2] || firstDismiss[1] > firstCopy[1]+firstCopy[3]), 'short Status rows need separate Copy details and Dismiss controls');
      state.pairHeight = panel[3];
    }
    if (stage === 52) assert(panel[3] > 0 && panel[3] < state.pairHeight, 'one short Status row did not shrink to its content');
    switch(stage) {
      case 0: assert(typeof document.mmltkStatusEnvironment === 'function', 'native acceptance environment bridge missing'); owner.statusEnvironment = true; document.mmltkStatusEnvironment(1); assert(remote.every(control=>control[2]>0 && control[3]>0), 'remote controls missing'); header(); textPixels('first'); { const [x,y]=point(scroll); mmltkIntegrationWheel(x,y,detail[3]*.45*scale,false,true); } break;
      case 1: semantics(state); textPixels('middle'); { const [x,y]=point(scroll); mmltkIntegrationWheel(x,y,detail[3]*2*scale,false,true); } break;
      case 2: semantics(state); textPixels('last'); { const [x,y]=point(scroll); mmltkIntegrationWheel(x,y,-detail[3]*2*scale,false,true); } break;
      case 3: textPixels('first'); assert(click(lineBox),'selectable detail click'); frame(()=>frame(()=> { key('a',false,true); frame(()=>frame(()=> { key('c',false,true); frame(()=>frame(()=> { key('Escape'); after(); })); })); })); return;
      case 4: assert(!opened(),'Escape failed'); assert(!document.getElementById('accessible.status.close'), 'closed Status exposes popup controls'); move(trigger); frame(()=>frame(()=> {
        assert(document.getElementById('accessible.navigation.status')?.getAttribute('aria-expanded') === 'false','Escape hover latch reopened inside the region');
        report({event:'integration.status.latch',control:'status.panel',detail:'escape-inside-closed',a:'1'});
        move(outside); frame(()=>frame(()=> { move(trigger); after(); }));
      })); return;
      case 5: {
        assert(opened(),'hover did not open');
        semantics(state);
        const left = Math.max(trigger[0], panel[0]), right = Math.min(trigger[0]+trigger[2], panel[0]+panel[2]);
        const top = trigger[1]+trigger[3];
        assert(right>left && panel[1]>=top, 'no connected Status hover path');
        move([left,top,right-left,panel[1]-top]);
        break;
      }
      case 6: assert(opened(),'connecting gap closed Status'); assert(click(close),'panel X dispatch'); break;
      case 7: assert(!opened(),'panel X failed'); move(trigger); break;
      case 8: assert(!opened(),'manual-close hover latch failed'); move(outside); frame(()=> { move(trigger); after(); }); return;
      case 9: assert(opened(),'leave/reentry did not rearm hover'); assert(click(trigger),'click-open dispatch'); break;
      case 10: assert(opened(),'mouse click unexpectedly closed'); move(outside); break;
      case 11: assert(!opened(),'click-open mouse leave failed'); key('Enter'); break;
      case 12: assert(opened(),'keyboard Enter did not open'); semantics(state); key('Tab'); break;
      case 13: assert(opened(),'keyboard traversal closed Status'); focusPixels(close); key('Tab',true); key('Escape'); break;
      case 14: assert(!opened(),'keyboard close failed'); focusPixels(trigger); key(' '); frame(()=>frame(()=> { if(document.getElementById('accessible.navigation.status')?.getAttribute('aria-expanded') !== 'true') { finish('failed'); return; } key('Escape'); frame(()=>frame(()=> { touch(trigger); after(); })); })); return;
      case 15: assert(opened(),'touch did not open'); move(outside); break;
      case 16: assert(opened(),'touch opening incorrectly depends on hover'); assert(click(outside),'outside press dispatch'); break;
      case 17: assert(!opened(),'outside press failed'); assert(mmltkIntegrationCanvasSize(320*scale,720*scale),'narrow canvas resize'); break;
      case 18: assert(Math.abs(css.width/scale-320)<1,'320px canvas did not settle'); header(false,true); move(trigger); break;
      case 19: assert(opened() && Math.abs(panel[2]-.6*css.width/scale)<1 && panel[0]>0 && panel[0]+panel[2]<css.width/scale,'narrow root popup geometry'); key('Escape'); mmltkIntegrationRestoreCanvasSize(); break;
      case 20: assert(!opened(),'narrow close failed'); assert(click(settings),'Settings dispatch'); break;
      case 21: assert(modal[2]>0,'Settings modal absent'); state.modal=modal.slice(); move(trigger); break;
      case 22: assert(opened() && modal[2]>0,'Status cannot open above Settings'); header(); modalPixels(modal); touchCovered(reset); break;
      case 23: assert(!opened() && modal[2]>0 && resetConfirm[2]===0,'outside activation escaped to modal'); assert(click(live),'guarded navigation dispatch'); break;
      case 24: assert(modal[2]>0 && run.every((value,index)=>Math.abs(value-state.run[index])<1),'modal navigation guard failed'); modalEvidence('settings'); assert(click(themeToggle),'theme toggle dispatch'); break;
      case 25: assert(modal[2]>0,'theme toggle dismissed modal'); move(trigger); break;
      case 26: assert(opened(),'Status reopening over themed modal failed'); header(); key('Escape'); frame(()=> { assert(click(themeToggle),'theme restore dispatch'); frame(()=> { assert(click(settingsClose),'Settings close dispatch'); after(); }); }); return;
      case 27: assert(!opened() && modal[2]===0,'Settings restoration failed'); move(trigger); {
        const start=performance.now(), samples=[];
        /// Sample the normal pulse every half second through its two-second cycle.
        const sample=()=> { if(integrationState!==owner) { finish('invalidated'); return; } const elapsed=performance.now()-start;
          if(elapsed >= samples.length*500) samples.push(header());
          if(samples.length<5) { frame(sample); return; }
          const reduced=owner.statusDraw.get('navigation.status').facts[7]===1;
          /// Sum absolute channel changes between two header fills.
          const distance=(a,b)=>a.reduce((sum,value,index)=>sum+Math.abs(value-b[index]),0);
          const excursion=Math.max(...samples.map(sample=>distance(samples[0],sample)));
          const correct=!reduced && excursion>6 && distance(samples[0],samples[4])<12;
          if(!correct) { report({event:'integration.failure',control:'navigation.status',detail:'Status two-second pulse pixels'}); finish('failed'); return; }
          state.elapsed = elapsed; report({event:'integration.status.pulse',control:'navigation.status',detail:'normal',a:'1',b:String(reduced),c:String(elapsed),d:'1'}); finish('observed');
        }; frame(sample); return;
      }
      case 28: document.mmltkStatusEnvironment(2); break;
      case 29: {
        assert(window.matchMedia('(prefers-reduced-motion: reduce)').matches && owner.statusDraw.get('navigation.status').facts[7] === 1, 'native reduced motion did not reach Status');
        const before=header(), start=performance.now();
        /// Confirm reduced-motion header colors stay stable after two seconds.
        const sample=()=> { if(integrationState!==owner) { finish('invalidated'); return; }
          if(performance.now()-start<2000) { frame(sample); return; }
          try { const after=header(); assert(before.every((value,index)=>Math.abs(value-after[index])<4),'reduced motion fill is animated');
            report({event:'integration.status.pulse',control:'navigation.status',detail:'reduced',a:'1',b:'1',c:String(performance.now()-start),d:'1'}); finish('observed');
          } catch(error) { report({event:'integration.failure',control:'navigation.status',detail:String(error)}); restoreStatusEnvironment(owner); finish('failed'); }
        }; frame(sample); return;
      }
      case 30: {
        document.mmltkStatusEnvironment(3);
        assert(document.hidden,'native window background transition did not hide the document');
        owner.statusTimer=setTimeout(()=> {
          if(integrationState!==owner) { finish('invalidated'); return; }
          const draws=owner.statusDrawCount;
          owner.statusTimer=setTimeout(()=> {
            if(integrationState!==owner) { finish('invalidated'); return; }
            const quiet=document.hidden && owner.statusDrawCount===draws;
            report({event:'integration.status.visibility',control:'navigation.status',detail:'native-hidden',a:String(quiet),b:String(draws),c:String(owner.statusDrawCount),d:'350'});
            restoreStatusEnvironment(owner);
            if(!quiet) { finish('failed'); return; }
            after();
          },350);
        },150); return;
      }
      case 31: assert(!document.hidden,'visibility restoration failed');
        report({event:'integration.status.exercise',control:'status.panel',detail:'rendered-input-complete',a:'32',b:'1',c:String(state.elapsed),d:'1'}); break;
      case 32: assert(!opened(),'last dismissal did not close Status'); header(true); assert(click(settings),'healthy Settings dispatch'); break;
      case 33: assert(modal[2]>0,'healthy theme modal missing'); assert(click(themeToggle),'healthy theme change'); break;
      case 34: header(true); assert(click(themeToggle),'healthy theme restore'); break;
      case 35: assert(click(settingsClose),'healthy Settings close'); break;
      case 36: assert(!opened() && modal[2]===0,'healthy modal restore failed'); header(true); break;
      case 37: {
        assert(!opened() && modal[2]===0,'Settings restoration before reset failed');
        const settingsButton = document.getElementById('accessible.navigation.settings');
        assert(settingsButton, 'semantic Settings action missing on the page');
        settingsButton.click();
        break;
      }
      case 38: assert(modal[2]>0 && reset[2]>0,'Settings reset control missing'); assert(click(reset),'reset confirmation dispatch'); break;
      case 39: assert(resetConfirm[2]>0,'reset confirmation absent'); move(outside); frame(()=> { move(trigger); after(); }); return;
      case 40: modalPixels(modal); assert(resetConfirm[2]>0,'reset confirmation lost'); touchCovered(resetCancel); break;
      case 41: assert(!opened() && resetConfirm[2]>0,'outside activation cancelled reset'); assert(click(live),'reset guarded navigation dispatch'); break;
      case 42: assert(resetConfirm[2]>0 && run.every((v,i)=>Math.abs(v-state.run[i])<1),'reset navigation guard failed'); modalEvidence('reset'); assert(click(resetCancel),'reset cancellation dispatch'); break;
      case 43: assert(resetConfirm[2]===0 && modal[2]>0,'reset cancellation failed'); assert(click(settingsClose),'reset Settings close'); break;
      case 44:
        assert(modal[2]===0 && browse[2]>0,'file dialog browse unavailable');
        assert(browse[0]>=0 && browse[1]>=trigger[1]+trigger[3] && browse[0]+browse[2]<=css.width/scale && browse[1]+browse[3]<=css.height/scale,
          'file dialog browse is outside the visible page');
        report({event:'integration.status.file_browse',control:'train.dataset.browse',bounds:browse,run,scale});
        assert(click(browse),'file dialog open dispatch'); break;
      case 45: assert(dialog[2]>0 && dialogStop[2]>0,'active file selector or its Cancel button is absent'); move(outside); frame(()=> { move(trigger); after(); }); return;
      case 46: modalPixels(dialog); header(); touchCovered(dialogStop); break;
      case 47:
        assert(!opened() && dialog[2]>0,'outside press cancelled file dialog');
        state.dialogRun=run.slice();
        report({event:'integration.status.navigation',control:'navigation.live',stage,run,dialog});
        assert(click(live),'file guarded navigation dispatch'); break;
      case 48:
        report({event:'integration.status.navigation',control:'navigation.live',stage,run,dialog});
        assert(dialog[2]>0 && run.every((v,i)=>Math.abs(v-state.dialogRun[i])<1),'file dialog navigation guard failed');
        modalEvidence('file-dialog'); assert(click(dialogStop),'file dialog cancel'); break;
      case 49: assert(dialog[2]===0 && modal[2]===0,'file dialog restoration failed'); break;
      case 50: assert(!opened(),'pair exercise starts closed'); key('Enter'); break;
      case 51: assert(opened() && firstDismiss[2]>0 && lastDismiss[2]>0,'two fixture rows not visible'); focusPixels(firstDismiss); key('Enter'); break;
      case 52: assert(opened(),'first row dismissal closed remaining row'); focusPixels(firstCopy); report({event:'integration.status.focus',control:'status.panel',detail:'next',a:'1'}); break;
      case 53: assert(firstCopy[1]<lastCopy[1],'second generated row not appended'); break;
      case 54: focusPixels(lastDismiss); key('Enter'); break;
      case 55: assert(opened(),'last row dismissal closed previous row'); focusPixels(firstCopy); report({event:'integration.status.focus',control:'status.panel',detail:'previous',a:'1'}); break;
      case 56: focusPixels(firstDismiss); key('Enter'); break;
      case 57: assert(!opened(),'final individual dismissal left popup open'); focusPixels(trigger); header(true); report({event:'integration.status.focus',control:'status.panel',detail:'trigger',a:'1'}); break;
      case 58: assert(!opened() && modal[2]===0 && dialog[2]===0 && !document.hidden,'Status restoration failed'); restoreStatusEnvironment(owner); break;
      default: throw new Error('unknown Status exercise stage');
    }
    report({event:'integration.status.input',control:'status.panel',detail:'canvas-and-input',a:String(stage),b:String(opened()),c:String(run[1]),d:String(tabs[0])});
    after();
  } catch(error) {
    failed(error);
  } };
  const healthy = [32,34,36,57].includes(stage);
  const painted = focused || (healthy ? 'navigation.status' : [22,40,46].includes(stage) ? 'status.close' : '');
  if (!painted) { exercise(); return; }
  /// Require a matching control draw after the most recent input. Verify the presented pixels
  /// separately from the cached geometry.
  const ready = () => {
    const draw = focused ? owner.statusFocusedDraw : owner.statusDraw?.get(painted);
    const target = painted === 'navigation.status' ? trigger : close;
    return draw?.control === painted && draw.input === owner.statusInput &&
      (!healthy || draw.facts[5] === 0) &&
      (!!focused || target.every((value,index)=>Math.abs(value-draw.facts[index])<.01));
  };
  /// Resume the status stage after a matching paint survives two more frames.
  paintWait = {control:painted, drawn:() => {
    if (!active || owner.statusPaintWait !== paintWait || !ready()) return;
    owner.statusPaintWait = undefined;
    report({event:'integration.status.paint_draw',control:painted,stage,input:owner.statusInput});
    frame(() => frame(() => {
      assert(ready(), 'Status control changed before presentation');
      exercise();
    }));
  }};
  owner.statusPaintWait = paintWait;
  report({event:'integration.status.paint_wait',control:painted,stage,input:owner.statusInput});
  paintWait.drawn();
}

/// Include exact source and presentation identities in a keypoint failure report.
function reportKeypointFailure(drawn, record) {
  report(record, `{"source":${drawn.sourceRevision},"presentation":${drawn.presentationRevision}}`);
}

/// Compare rendered keypoint patches with expected colors for the specified frame.
export function mmltkIntegrationKeypointPixels(receipt, source, presentation, patches, region, empty, analyzed, stage, oks, callback) {
  const probe = admitProbe(receipt, callback, {control:receipt?.control, source, presentation});
  if (!probe) return;
  const {completed} = probe;
  patches = Array.from(patches); region = Array.from(region); oks = Array.from(oks);
  integrationFrame(() => integrationFrame(() => {
    const canvas = probe.sample();
    if (!canvas) return;
    try {
      if (region.length !== 4 || !region.every(Number.isFinite) || patches.length % 7 !== 0 || !patches.every(Number.isFinite)) throw new Error('invalid paired keypoint probe');
      const snapshot = canvasSnapshot(canvas);
      let matched = 0, sampled = 0, variation = 0;
      const cleanImport = stage === 'live-import-clean', catalogImage = stage === 'catalog-pe-image';
      if (cleanImport) {
        if (empty || !patches.length) throw new Error('missing former Live overlay coordinates');
        const mismatches = [];
        // Edge anchors can round into the workspace border at fractional image
        // bounds. Use the nearest pixel fully covered by this exact image.
        const left = Math.max(0, Math.ceil(region[0])), top = Math.max(0, Math.ceil(region[1]));
        const right = Math.min(canvas.width, Math.floor(region[0]+region[2])), bottom = Math.min(canvas.height, Math.floor(region[1]+region[3]));
        if (right <= left || bottom <= top) throw new Error('clean imported image has no covered pixels');
        for (let i=0; i<patches.length; i+=7) {
          const x = Math.max(left, Math.min(right-1, Math.floor(patches[i]))), y = Math.max(top, Math.min(bottom-1, Math.floor(patches[i+1])));
          if (x < 0 || y < 0 || x >= canvas.width || y >= canvas.height) throw new Error('former Live overlay outside canvas');
          const pixel = snapshot.getImageData(x,y,1,1).data;
          ++sampled;
          if (Math.abs(pixel[0]-16) <= 12 && Math.abs(pixel[1]-24) <= 12 && pixel[2] >= 36 && pixel[2] <= 108) ++matched;
          else if (mismatches.length < 8) mismatches.push({index:i/7, point:[x,y], observed:Array.from(pixel)});
        }
        if (matched !== sampled) {
          reportKeypointFailure(receipt.drawn, {event:'integration.keypoint.clean_import_mismatch', control:stage, sampled, matched, mismatches});
          throw new Error('removed Live object left burned analysis pixels');
        }
      } else if (catalogImage) {
        if (empty || patches.length) throw new Error('catalog PE image has invalid probe inputs');
        const [x,y,w,h] = region;
        const left = Math.max(0, Math.ceil(x + w*.1)), top = Math.max(0, Math.ceil(y + h*.1));
        const width = Math.min(canvas.width-left, Math.floor(w*.8)), height = Math.min(canvas.height-top, Math.floor(h*.8));
        if (width < 1 || height < 1) throw new Error('catalog PE image is outside canvas');
        const pixels = snapshot.getImageData(left,top,width,height).data;
        for (let i=0; i<pixels.length; i+=4) {
          ++sampled;
          if (pixels[i+3] === 255) ++matched;
          variation = Math.max(variation, Math.abs(pixels[i]-pixels[0]), Math.abs(pixels[i+1]-pixels[1]), Math.abs(pixels[i+2]-pixels[2]));
        }
        if (matched !== sampled || variation <= 12) throw new Error('catalog PE operation has no rendered source pixels');
      } else if (empty) {
        if (patches.length) throw new Error('empty analysis retained skeleton patches');
        const [x,y,w,h] = region;
        const left = Math.max(0, Math.ceil(x + w * .2)), top = Math.max(0, Math.ceil(y + h * .2));
        const width = Math.min(canvas.width - left, Math.floor(w * .6)), height = Math.min(canvas.height - top, Math.floor(h * .6));
        if (width <= 0 || height <= 0) throw new Error('capture image is outside canvas');
        const pixels = snapshot.getImageData(left, top, width, height).data;
        for (let i=0; i<pixels.length; i+=4) {
          ++sampled;
          if (Math.abs(pixels[i]-16) <= 12 && Math.abs(pixels[i+1]-24) <= 12 && pixels[i+2] >= 36 && pixels[i+2] <= 108) ++matched;
        }
        if (matched < sampled * .7) throw new Error('capture-only or zero-detection pixels lost original source');
      } else {
        if (!patches.length) throw new Error('missing native skeleton coordinates');
        const mismatches = [];
        for (let i=0; i<patches.length; i+=7) {
          const [x,y,r,g,b,tolerance,radius] = patches.slice(i,i+7);
          const left = Math.max(0, Math.floor(x-radius)), top = Math.max(0, Math.floor(y-radius));
          const width = Math.min(canvas.width-left, Math.ceil(radius*2+1)), height = Math.min(canvas.height-top, Math.ceil(radius*2+1));
          if (width <= 0 || height <= 0) throw new Error('native joint outside canvas');
          const pixels = snapshot.getImageData(left,top,width,height).data;
          let found = false, nearest = 0, difference = Infinity;
          for (let j=0; j<pixels.length; j+=4) {
            const error = Math.max(Math.abs(pixels[j]-r), Math.abs(pixels[j+1]-g), Math.abs(pixels[j+2]-b));
            if (error < difference) { difference = error; nearest = j; }
            if (error <= tolerance) {found = true; break;}
          }
          if (!found && mismatches.length < 8) mismatches.push({index:i/7, point:[x,y], expected:[r,g,b], tolerance, search:[left,top,width,height], nearest:Array.from(pixels.slice(nearest,nearest+4)), difference});
          ++sampled; if (found) ++matched;
        }
        if (matched !== sampled) {
          reportKeypointFailure(receipt.drawn, {event:'integration.keypoint.pixel_mismatch', control:stage, sampled, matched, region, mismatches});
          throw new Error('completed skeleton pixels disagree with paired native coordinates/colors');
        }
      }
      let oksPixels = 0;
      if (stage === 'keypoint-validate') {
        if (oks.length !== 4 || !oks.every(Number.isFinite)) throw new Error('missing rendered OKS result');
        const [x,y,w,h] = oks.map(Math.floor);
        if (x < 0 || y < 0 || w < 1 || h < 1 || x+w > canvas.width || y+h > canvas.height) throw new Error('OKS result is outside the canvas');
        const pixels = snapshot.getImageData(x,y,w,h).data;
        for (let i=4; i<pixels.length; i+=4) if (Math.max(Math.abs(pixels[i]-pixels[0]),Math.abs(pixels[i+1]-pixels[1]),Math.abs(pixels[i+2]-pixels[2])) > 24) ++oksPixels;
        if (oksPixels < 12) throw new Error('OKS result has no rendered text');
      }
      report({event:'integration.workflow.pixels', control:receipt.control, detail:stage, a:String(source), b:String(presentation), c:String(sampled), d:String(matched), matched:true, native_joints:cleanImport ? 0 : patches.length/7, source_samples:cleanImport || catalogImage ? sampled : 0, clean_import:cleanImport, catalog_image:catalogImage, variation, analyzed_empty:empty && analyzed, analyzed, oks_pixels:oksPixels, current_receipt:probeCurrent(receipt), drawn_source:String(receipt.drawn.sourceRevision), drawn_presentation:String(receipt.drawn.presentationRevision)});
      completed('observed', sampled, matched);
    } catch (error) {
      reportKeypointFailure(receipt.drawn, {event:'integration.keypoint.failed', detail:String(error), control:stage});
      completed('failed');
    }
  }));
}

// Coordinates are backing pixels of the actual GPU draw. The parent owns the
// producer's independently known colors. Host observation records no RGB data.
/// Collect screen fixture evidence for the exact draw while omitting host RGB data.
export function mmltkIntegrationScreenPixels(receipt, key, stage, fields, facts, image, crop, boxes, skeletonBounds, host, callback) {
  const probe = admitProbe(receipt, callback, {key});
  if (!probe) return;
  const {completed} = probe;
  facts = Array.from(facts);
  image = Array.from(image);
  crop = Array.from(crop);
  boxes = Array.from(boxes);
  skeletonBounds = Array.from(skeletonBounds);
  const [analyzed,sw,sh,ox,oy,w,h,scale,preview,bw,bh,markerSize,...otherCrops] = facts;
  /// Read screen samples only while the requested canvas remains current.
  const sample = () => {
    const canvas = probe.sample();
    if (!canvas) return;
    try {
      const [x,y,iw,ih] = image;
      const [cx,cy,cw,ch] = crop;
      if (![...facts,...image,...crop,...boxes,...skeletonBounds].every(Number.isFinite) || boxes.length % 4 || skeletonBounds.length % 4 || Math.min(w,h,sw,sh,iw,ih) <= 0)
        throw new Error('invalid screen draw extent');
      const samples = [];
      if (!host) {
        const context = canvasSnapshot(canvas);
        /// Map a backing pixel to its source coordinate and classify uncovered crop gaps.
        const read = (px,py,kind) => {
          const ax = Math.floor(px), ay = Math.floor(py);
          if (ax < 0 || ay < 0 || ax >= canvas.width || ay >= canvas.height) throw new Error('screen probe is outside the canvas');
          const sx = ox + Math.min(w-1, Math.max(0,Math.floor((ax+0.5-x)/iw*w)));
          const sy = oy + Math.min(h-1, Math.max(0,Math.floor((ay+0.5-y)/ih*h)));
          if (!preview && otherCrops.length && !otherCrops.some((_, i) => i % 4 === 0 &&
            sx >= otherCrops[i] && sx < otherCrops[i] + otherCrops[i+2] &&
            sy >= otherCrops[i+1] && sy < otherCrops[i+1] + otherCrops[i+3]))
            kind = kind === 'edge' ? 'gap-edge' : 'gap';
          samples.push([sx,sy,kind,...context.getImageData(ax,ay,1,1).data]);
        };
        /// Pick a 32-pixel cell center inside the sampled crop margins.
        const centered = (fraction,origin,extent) => Math.max(origin+4,Math.min(origin+extent-5,
          32*Math.floor((origin+fraction*extent)/32)+16));
        const points = [];
        for (const fx of [.05,.26,.51,.76,.95]) for (const fy of [.07,.31,.53,.73,.94])
          points.push([x+(centered(fx,ox,w)-ox+.5)/w*iw, y+(centered(fy,oy,h)-oy+.5)/h*ih]);
        if (preview) for (let i=0;i<otherCrops.length;i+=4) {
          const [rx,ry,rw,rh] = otherCrops.slice(i,i+4);
          points.push([x+(centered(.5,rx,rw)-ox+.5)/w*iw, y+(centered(.5,ry,rh)-oy+.5)/h*ih]);
        }
        /// Reserve likely caption rows when selecting unobstructed source pixels.
        const captionRow = (py,top) => py>=top-20*scale && py<=Math.max(top,y+20*scale);
        for (const [px,py] of points) {
          // Leave overlays enabled and select clean margins using the exact
          // paired boxes/joints, including captions that extend beyond a box.
          const fx = (px-x)/iw, fy = (py-y)/ih;
          if (analyzed && !preview && fy < .9 && !(fy > .5 && (fx < .1 || fx > .9))) continue;
          if (analyzed && !preview) {
            const localX = (px-x)/iw*w, localY = (py-y)/ih*h;
            const mx = Math.max(8,2*w/iw), my = Math.max(8,2*h/ih);
            let covered = false;
            for (let i=0;i<boxes.length;i+=4) {
              const [left,top,right,bottom] = boxes.slice(i,i+4);
              // Conservatively reserve the complete caption row, including
              // glyph padding, rather than duplicating Iced text measurement.
              covered ||= localY>=top-my && localY<=top+32*scale*h/ih;
              covered ||= localX>=left-mx && localX<=right+mx &&
                (Math.abs(localY-top)<=my || Math.abs(localY-bottom)<=my);
              covered ||= localY>=top-my && localY<=bottom+my &&
                (Math.abs(localX-left)<=mx || Math.abs(localX-right)<=mx);
            }
            for (let i=0;i<skeletonBounds.length;i+=4) {
              covered ||= localX>=skeletonBounds[i]-mx && localX<=skeletonBounds[i+2]+mx &&
                localY>=skeletonBounds[i+1]-my && localY<=skeletonBounds[i+3]+my;
            }
            if (covered) continue;
          }
          if (preview && (Math.abs(px-cx)<8*scale || Math.abs(px-(cx+cw))<8*scale ||
            captionRow(py,cy) || Math.abs(py-cy)<8*scale || Math.abs(py-(cy+ch))<8*scale)) continue;
          let tint = 0, cropBorder = false;
          if (preview) for (let i=0;i<otherCrops.length;i+=4) {
            const [rx,ry,rw,rh] = otherCrops.slice(i,i+4);
            const left=x+rx/sw*iw, top=y+ry/sh*ih, right=left+rw/sw*iw, bottom=top+rh/sh*ih;
            cropBorder ||= captionRow(py,top) || (py>=top-8*scale && py<=bottom+8*scale &&
              (Math.abs(px-left)<8*scale || Math.abs(px-right)<8*scale)) ||
              (px>=left-8*scale && px<=right+8*scale &&
              (Math.abs(py-top)<8*scale || Math.abs(py-bottom)<8*scale));
            if (px>left && px<right && py>top && py<bottom) ++tint;
          }
          if (cropBorder) continue;
          read(px,py,tint ? `crop-tint-${tint}` : preview && !otherCrops.length &&
            (px<cx || py<cy || px>cx+cw || py>cy+ch) ? 'shaded' : 'clean');
        }
        if (markerSize && ['Initial','Refreshed','Restarted','RestartedRefreshed'].includes(stage)) {
          const mx = Math.floor(sw / 2) + 2 + markerSize / 2;
          const my = Math.floor(sh / 2) + 2 + markerSize / 2;
          let tint = 0;
          if (preview) for (let i=0;i<otherCrops.length;i+=4) {
            const [rx,ry,rw,rh] = otherCrops.slice(i,i+4);
            if (mx>rx && mx<rx+rw && my>ry && my<ry+rh) ++tint;
          }
          read(x + (mx - ox + .5) / w * iw, y + (my - oy + .5) / h * ih, tint ? `crop-tint-${tint}` : 'marker');
        }
        if (preview) {
          /// Inspect fully covered crop handle interiors near fractional image edges.
          const handle = (px,py) => read(
            Math.max(Math.ceil(x)+.5,Math.min(Math.floor(x+iw)-.5,px)),
            Math.max(Math.ceil(y)+.5,Math.min(Math.floor(y+ih)-.5,py)), 'handle');
          handle(cx,cy);
          handle(cx+cw,cy+ch);
        } else {
          // Just inside former crop handles, where baked UI decorations would appear.
          read(x+1,y+1,'edge');
          read(x+iw-2,y+ih-2,'edge');
        }
        if (!samples.length) throw new Error('screen canvas produced no samples');
      }
      if (!probe.sample()) return;
      report({event:'integration.screen.draw',stage,control:receipt.control,
        analyzed:!!analyzed,extent:[sw,sh],sampled:[ox,oy,w,h],image,crop,preview:!!preview,
        bounds:[bw,bh],scale,dpr:window.devicePixelRatio,host,samples,other_crops:otherCrops,boxes:host?[]:boxes,skeleton_bounds:host?[]:skeletonBounds}, fields);
      completed('observed',1,1);
    } catch (error) {
      if (!probe.sample()) return;
      report({event:'integration.screen.probe_error',stage,error:String(error)});
      completed('failed',0,0);
    }
  };
  sampleLiveDraw(receipt, sample);
}

/// Dispatch one acknowledged review gesture or verify contrast in a visible text region.
export function mmltkIntegrationReviewInput(receipt, key, points, delivered) {
  const coords = Array.from(points);
  if (coords.length===4 && key==='visible-text' && integrationDriver && coords.every(Number.isFinite)) {
    const done=integrationCompletion(result=>delivered(result==='observed'));
    integrationFrame(()=>{
      try {
        const canvas=document.querySelector('canvas');
        const css=canvas.getBoundingClientRect();
        const sx=canvas.width/css.width, sy=canvas.height/css.height;
        const [x,y,w,h]=coords;
        const left=Math.max(0,Math.floor(x*sx)), top=Math.max(0,Math.floor(y*sy));
        const width=Math.min(canvas.width-left,Math.floor(w*sx)),height=Math.min(canvas.height-top,Math.floor(h*sy));
        if(width<3 || height<3){done('failed');return;}
        const pixels=canvasSnapshot(canvas).getImageData(left,top,width,height).data;
        let low=255,high=0;
        for(let i=0;i<pixels.length;i+=4){
          const value=(pixels[i]+pixels[i+1]+pixels[i+2])/3;
          low=Math.min(value,low);high=Math.max(value,high);
        }
        done(high-low>30 ? 'observed' : 'failed');
      } catch {done('failed');}
    });
    return 1;
  }
  if (coords.length !== 4 || !coords.every(Number.isFinite) || !integrationDriver) return 0;
  const done = integrationCompletion(status => delivered(status === 'observed'));
  integrationMicrotask(() => {
    if (key && (!probeCurrent(receipt) || receipt.drawn.key !== key)) {
      done('invalidated');
      return;
    }
    const canvas = document.querySelector('canvas');
    if (!canvas) { done('failed'); return; }
    const rect = canvas.getBoundingClientRect();
    const [x0,y0,x1,y1] = coords.map((v,i) => key ? v*(i%2 ? rect.height/canvas.height : rect.width/canvas.width) : v);
    report({event:'integration.review.input',control:receipt?.control ?? '',
      gesture:!!key,points:coords,css_points:[x0,y0,x1,y1],
      canvas:[canvas.width,canvas.height],css:[rect.width,rect.height]});
    try {
      if (x0===x1 && y0===y1) {
        integrationClick(canvas,rect,x0,y0);
      } else {
        canvas.dispatchEvent(integrationPointer(rect,x0,y0,'pointermove',0));
        canvas.dispatchEvent(integrationPointer(rect,x0,y0,'pointerdown',1));
        canvas.dispatchEvent(integrationPointer(rect,x1,y1,'pointermove',1));
        canvas.dispatchEvent(integrationPointer(rect,x1,y1,'pointerup',0));
      }
      mmltkIntegrationPresentationSettled(done);
    } catch { done('failed'); }
  });
  return 1;
}

/// Check review layers, edits and restored imagery against the requested stage and draw key.
export function mmltkIntegrationReviewPixels(receipt,key,stage,points,callback) {
  const probe = admitProbe(receipt, callback, {key});
  if (!probe) return;
  const {completed: done} = probe;
  const coords = Array.from(points);
  sampleLiveDraw(receipt, () => {
    const canvas = probe.sample();
    if (!canvas) return;
    try {
      const reader=canvasSnapshot(canvas);
      if (['Neon','NeonOpacity','BlackWhiteEdges'].includes(stage)) {
        const [x,y,w,h]=coords.map(Math.floor);
        const pixels=reader.getImageData(x,y,w,h).data;
        let green=0,gray=0,black=0,white=0,bright=0;
        for(let i=0;i<pixels.length;i+=4) {
          const [r,g,b]=pixels.subarray(i,i+3);
          if(g>r+40 && g>b+40) ++green;
          if(Math.max(r,g,b)-Math.min(r,g,b)<=3) ++gray;
          if(Math.max(r,g,b)<10) ++black;
          if(Math.min(r,g,b)>245) ++white;
          if(Math.min(r,g,b)>127) ++bright;
        }
        // Fitted viewers interpolate one-source-pixel edges. Require a visible
        // bright edge population and a white peak without treating every edge
        // pixel as an unscaled source sample.
        const match=stage==='BlackWhiteEdges' ? gray>pixels.length/4*.98 && black>8 && bright>8 && white>0 : green>8;
        report({event:'integration.live.review_pixels',control:receipt.control,detail:stage,green,gray,black,white,bright});
        done('observed',1,Number(match));
        return;
      }
      if (['CaptionGeometry','NoCaption','Caption','Crossed'].includes(stage)) {
        const [x,y,w,h]=coords.map(Math.floor);
        const pixels=reader.getImageData(x,y,w,h).data;
        if(stage==='CaptionGeometry') {
          receipt.owner.reviewEnabledCaption=pixels;
          done('observed',1,1);
          return;
        }
        if(stage==='NoCaption') {
          receipt.owner.reviewPlainCaption=pixels;
          done('observed',1,1);
          return;
        }
        const before=receipt.owner.reviewPlainCaption;
        if(!before || before.length!==pixels.length) throw new Error('caption viewport changed');
        let different=0;
        for(let i=0;i<pixels.length;i+=4) {
          if(Math.max(Math.abs(before[i]-pixels[i]),Math.abs(before[i+1]-pixels[i+1]),Math.abs(before[i+2]-pixels[i+2]))>12) ++different;
        }
        if(stage==='Caption') {
          const enabled=receipt.owner.reviewEnabledCaption;
          if(!enabled || enabled.length!==pixels.length || pixels.some((v,i)=>Math.abs(v-enabled[i])>12))
            throw new Error('Re-enabled proposal caption differs from its first physical draw');
          receipt.owner.reviewCaptionChanges=different;
        }
        const matches=stage==='Caption' ? different>4 : different<receipt.owner.reviewCaptionChanges/2;
        report({event:'integration.live.review_pixels',control:receipt.control,detail:stage,a:different,b:pixels.length/4});
        done('observed',1,Number(matches));
        return;
      }
      if (['Proposals','Filtered','Inherited','Contained','Excluded'].includes(stage)) {
        const [x,y,w,h]=coords.map(Math.floor);
        if(w<1 || h<1) throw new Error('missing rendered proposal bounds');
        const pixels=reader.getImageData(x,y,w,h).data;
        const areaKey=(stage==='Contained'||stage==='Excluded') ? 'reviewAllowed' : 'reviewProposals';
        if(stage==='Proposals'||stage==='Contained') {
          receipt.owner[areaKey]={w,h,pixels};
          done('observed',1,1);
        } else {
          const before=receipt.owner[areaKey];
          if(!before || before.w!==w || before.h!==h) throw new Error('held proposal viewport changed');
          let changed=0;
          for(let i=0;i<pixels.length;i+=4) {
            if(Math.max(...[0,1,2].map(c=>Math.abs(pixels[i+c]-before.pixels[i+c])))>12) ++changed;
          }
          const expectChange=stage==='Excluded' || (stage==='Filtered' && coords[4]===1);
          const match=expectChange ? changed>8 : changed<8;
          report({event:'integration.live.review_pixels',control:receipt.control,detail:stage,a:changed,b:w*h});
          done('observed',1,Number(match));
        }
        return;
      }
      const pixels=[];
      for(let i=0;i<coords.length;i+=2) {
        const x=Math.floor(coords[i]),y=Math.floor(coords[i+1]);
        if(x<0 || y<0 || x>=canvas.width || y>=canvas.height) throw new Error('review pixel outside canvas');
        pixels.push(Array.from(reader.getImageData(x,y,1,1).data).slice(0,3));
      }
      if(pixels.length!==5) throw new Error('missing source samples');
      if(stage==='AnnotationBase') {
        receipt.owner.reviewAnnotation=pixels;
        done('observed',pixels.length,pixels.length);
        return;
      }
      const clean=stage.startsWith('Annotation') ? receipt.owner.reviewAnnotation : receipt.owner.reviewClean;
      let checks;
      if(stage==='Clean') {
        checks=pixels.map(([r,g,b],i)=>i===4 ? Math.max(r,g,b)<64 : r>210 && g<40 && b<40);
        if(checks.every(Boolean)) receipt.owner.reviewClean=pixels;
      } else {
        if(!clean) throw new Error('clean receipt missing');
        checks=pixels.map((rgb,i)=>{
          const [r,g,b]=rgb;
          const [baseR,baseG,baseB]=clean[i];
          const selected=i<3;
          const close=Math.max(...rgb.map((v,c)=>Math.abs(v-clean[i][c])))<=9;
          switch(stage) {
            case 'HiddenLayer': case 'Subtract': case 'Redo': case 'AnnotationRestored': return close;
            case 'ShownLayer': case 'Amplify': case 'Undo': return selected ? g>baseG+10 && r>180 && b<50 : close;
            case 'Annotation': case 'AnnotationAgain': return selected ? Math.abs(r-255)+Math.abs(g-80)+b < Math.abs(baseR-255)+Math.abs(baseG-80)+baseB-8 : close;
            case 'Suppress': return selected ? b>baseB+18 && r<baseR-12 : close;
            case 'Invert': return selected ? close : b>baseB+16;
            default: return false;
          }
        });
      }
      report({event:'integration.live.review_pixels',control:receipt.control,detail:stage,
        a:checks.length,b:checks.filter(Boolean).length,pixels,source:String(receipt.drawn.sourceRevision)});
      done('observed',checks.length,checks.filter(Boolean).length);
    } catch(error) {
      report({event:'integration.failure',detail:String(error)});
      done('failed');
    }
  });
}
