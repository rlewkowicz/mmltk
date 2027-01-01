import assert from 'node:assert/strict';
import test from 'node:test';
import * as browser from '../src/integration_control/browser.mjs';

const gallery = 'explore.gallery.workspace';
const detail = 'explore.detail.workspace';
const workspace = 'workflow.visual.workspace';
// Each rounds to the same Number as its immediate predecessor.
const largeSource = 2n ** 53n + 5n;
const largePresentation = largeSource + 4n;

// Exercise the runtime module with bounded browser effects. No probe or input
// algorithm is reproduced here; frames and microtasks are delivered explicitly.
function canvasFixture(t, diagnostics = false, driver = true) {
  const original = [];
  const install = (name, value) => {
    original.push([name, Object.getOwnPropertyDescriptor(globalThis, name)]);
    Object.defineProperty(globalThis, name, {value, configurable: true, writable: true});
  };
  const microtasks = [], frames = [], events = [], keys = [], reports = [], lines = [];
  const allocations = {maps: 0, sets: 0, scratch: 0, reads: 0, copies: 0, listeners: 0, clock: 0};
  const css = {x: 0, y: 0, left: 0, top: 0, width: 640, height: 480};
  const canvas = {
    width: 640, height: 480,
    style: {
      values: new Map(),
      getPropertyValue(name) { return this.values.get(name)?.[0] ?? ''; },
      getPropertyPriority(name) { return this.values.get(name)?.[1] ?? ''; },
      setProperty(name, value, priority = '') { this.values.set(name, [value, priority]); },
      removeProperty(name) { this.values.delete(name); },
    },
    getBoundingClientRect: () => css,
    dispatchEvent: event => {
      events.push(event.type);
      if (event.key) keys.push([event.type, event.key, event.ctrlKey]);
      return true;
    },
  };
  const listeners = new Map();
  const sampling = {pixel: () => [64, 64, 64, 255], error: undefined};
  const NativeMap = Map, NativeSet = Set;
  install('Map', class extends NativeMap { constructor(...args) { super(...args); allocations.maps++; } });
  install('Set', class extends NativeSet { constructor(...args) { super(...args); allocations.sets++; } });
  install('document', {getElementById: () => null, querySelector: () => canvas, activeElement: canvas, hasFocus: () => true, visibilityState: 'visible'});
  install('window', {
    devicePixelRatio: 1,
    addEventListener: (type, callback) => { allocations.listeners++; listeners.set(type, callback); },
    removeEventListener: (type) => { allocations.listeners--; listeners.delete(type); },
  });
  install('performance', {now: () => { allocations.clock++; return 0; }});
  install('dump', line => { lines.push(line); reports.push(JSON.parse(line)); });
  install('PointerEvent', class { constructor(type, fields) { this.type = type; Object.assign(this, fields); } });
  install('WheelEvent', class { static DOM_DELTA_PIXEL = 0; static DOM_DELTA_LINE = 1; constructor(type, fields) { this.type = type; Object.assign(this, fields); } });
  install('KeyboardEvent', class { constructor(type, fields) { this.type = type; Object.assign(this, fields); } });
  install('queueMicrotask', callback => microtasks.push(callback));
  install('requestAnimationFrame', callback => frames.push(callback));
  install('OffscreenCanvas', class {
    constructor(width, height) { this.width = width; this.height = height; allocations.scratch++; }
    getContext() {
      let sourceX = 0, sourceY = 0;
      return {
        clearRect() {}, drawImage(source, x, y) {
          if (source === canvas) allocations.copies++;
          sourceX = x; sourceY = y;
        },
        getImageData(x, y, width, height) {
          allocations.reads++;
          sampling.lastRead = [x, y, width, height];
          if (sampling.error) throw sampling.error;
          if (sampling.data) return {data: sampling.data, width, height};
          if (sampling.raster) {
            const data = new Uint8ClampedArray(width * height * 4);
            for (let row = 0; row < height; ++row) for (let column = 0; column < width; ++column) {
              data.set(sampling.raster(x + column, y + row), (row * width + column) * 4);
            }
            return {data, width, height};
          }
          const pixel = sampling.pixel(sourceX + x, sourceY + y);
          return {data: Uint8ClampedArray.from({length: width * height * 4}, (_, i) => pixel[i % 4]), width, height};
        },
      };
    }
  });
  browser.mmltkIntegrationDriver(driver);
  browser.mmltkIntegrationInitialize(diagnostics);
  t.after(() => {
    browser.mmltkIntegrationInitialize(false);
    browser.mmltkIntegrationDriver(false);
    for (const [name, descriptor] of original.reverse()) {
      if (descriptor) Object.defineProperty(globalThis, name, descriptor);
      else delete globalThis[name];
    }
  });
  const drain = (queue, remaining = 32) => {
    while (queue.length) {
      assert.ok(remaining-- > 0, 'bounded asynchronous handoff');
      queue.shift()();
    }
  };
  return {install, canvas, css, sampling, allocations, events, keys, reports, lines, frames, microtasks,
    input: (type, fields = {}) => listeners.get(type)?.({type, ...fields}),
    flushMicrotasks: limit => drain(microtasks, limit), flushFrames: () => drain(frames)};
}

function assertQuiet(fixture) {
  assert.deepEqual(fixture.allocations, {maps: 0, sets: 0, scratch: 0, reads: 0, copies: 0, listeners: 0, clock: 0});
  assert.deepEqual(fixture.reports, []);
}

for (const end of ['finish', 'reset', 'setup failure']) {
  test(`the integration page retains and restores source observation across inspector calls: ${end}`, t => {
    const f = canvasFixture(t);
    const messages = [], writes = [], timers = new Set();
    class Socket {
      static OPEN = 1;
      readyState = Socket.OPEN;
      constructor(path) { this.url = 'ws://127.0.0.1:1234/' + path; }
      send(bytes) { writes.push(bytes[0]); }
    }
    class Incoming {
      get data() { return this.payload; }
    }
    f.install('WebSocket', Socket);
    f.install('MessageEvent', Incoming);
    f.install('setTimeout', callback => { timers.add(callback); return callback; });
    f.install('clearTimeout', callback => timers.delete(callback));
    window.location = {host: '127.0.0.1:1234'};
    window.devicePixelRatio = 1;
    let observer, restored = false;
    window.mmltkInspector = {observeWorkspace(_frames, undo, _result, _marked, callbacks) {
      undo.push(() => { restored = true; });
      observer = callbacks;
      if (end === 'setup failure') throw Error('unavailable encoder');
    }};
    const send = Socket.prototype.send, get = Object.getOwnPropertyDescriptor(Incoming.prototype, 'data').get;
    const call = window.mmltkIntegrationWithheld;
    const sources = JSON.stringify([{kind: '1', control: gallery}]);
    if (end === 'setup failure') {
      assert.throws(() => call('start', sources), /unavailable encoder/);
    } else {
      assert.equal(call('start', sources, end === 'finish'), true);
      const project = new Socket('mmltk?session=fixture'), foreign = new Socket('other');
      let ingress = 0, maximumIngress = 0;
      const receive = event => {
        maximumIngress = Math.max(maximumIngress, ++ingress);
        queueMicrotask(() => { --ingress; });
        messages.push(event.data[0]);
      };
      project.onmessage = foreign.onmessage = receive;
      project.send(Uint8Array.of(1));
      const memory = new WebAssembly.Memory({initial: 1});
      const pending = new Uint8Array(memory.buffer, 16, 1);
      pending[0] = 2;
      project.send(pending);
      memory.grow(1);
      assert.equal(pending.byteLength, 0);
      foreign.send(Uint8Array.of(3));
      assert.deepEqual(writes, [1, 3]);
      const event = Object.assign(new Incoming(), {currentTarget: project, payload: Uint8Array.of(4)});
      project.onmessage(event);
      const incoming = Array.from({length: 70}, (_, index) => index + 5);
      for (const value of incoming) {
        project.onmessage(Object.assign(new Incoming(), {currentTarget: project, payload: Uint8Array.of(value)}));
      }
      assert.deepEqual(messages, []);
      assert.deepEqual(call('read'), {completed: 0, holding: true, overflow: false});
      if (end === 'finish') {
        observer.offer({kind: '1', publication: '17'});
        const product = {kind: '1', control: gallery, arena: '00000000000000000000000000000001', source: '3', publication: '17', fd_verified: true};
        const pass = {label: 'iced_wgpu render pass', image_draws: 1, canvas_target: {texture: 7, view: 1}, products: [product]};
        const frame = {submission: 2, canvas_texture_at_submit: 7, encode_ms: 1,
          pass_records: [pass]};
        const submit = (buffer, index = 0, draw = 0) => observer.submitted(buffer,buffer.pass_records[index].products[draw],index,draw);
        const selected = buffer => {
          const [index, draw] = buffer.selected_draw;
          return buffer.pass_records[index].products[draw];
        };
        const next = (n, fields = {}) => ({...frame, submission: n,
          pass_records: [{...pass, products: [{...product, publication: String(n), ...fields}]}]});
        submit({...frame, pass_records: [{...pass, canvas_target: null}, pass]});
        assert.equal(call('read').completed, 0);
        submit(frame);
        assert.deepEqual(messages, []);
        f.flushMicrotasks(300);
        assert.deepEqual(call('read'), {completed: 1, holding: false, overflow: false});
        browser.mmltkIntegrationExpectExploreWithdrawal();
        const priorArena = '00000000000000000000000000000001';
        const route = '00000000000000000000000000000002';
        const canvas = {submission: 3, canvas_texture_at_submit: 7, pass_records: [{image_draws: 0, canvas_target: {texture: 7}}]};
        f.input('gpuexternaltexturewithdrawn', {isTrusted: true, detail: route + ':1:1:2'});
        observer.canvas(canvas);
        assert.equal(call('read').holding, true);
        f.input('gpuexternaltexturewithdrawn', {isTrusted: true, detail: route + ':1:1:3'});
        f.input('gpuexternaltextureretiring', {isTrusted: true, detail: priorArena});
        observer.canvas(canvas);
        f.flushMicrotasks();
        for (let n = 18; n <= 273; ++n) {
          const successive = next(n);
          submit(successive);
          submit(successive);
        }
        submit(next(274, {fd_verified: false}));
        submit({...next(275), canvas_texture_at_submit: 8});
        const result = call('finish');
        assert.equal(selected(result.frames[0]).publication, '17');
        assert.equal(result.evicted, 1);
        assert.equal(result.submitted_copies.length, 256);
        assert.equal(selected(result.submitted_copies[0]).publication, '18');
        assert.equal(selected(result.submitted_copies.at(-1)).publication, '273');
        assert.deepEqual(result.submitted_copies[0].pass_records, next(18).pass_records);
        assert.equal(result.withdrawal.fd.through, '3');
        assert.equal(result.withdrawal.fd.arena, route);
        assert.equal(result.withdrawal.retirement.arena, priorArena);
        assert.equal(result.frames[0].blocked_records, 72);
        assert.equal(call('start', '[]', true), true);
        assert.equal(Socket.prototype.send, send);
        assert.equal(Object.getOwnPropertyDescriptor(Incoming.prototype, 'data').get, get);
        const second = {...product, publication: '19'};
        const shared = {...frame, pass_records: [{...pass, image_draws: 2, products: [product, second]}]};
        submit(shared);
        submit(shared, 0, 1);
        f.input('pagehide', {});
        const submitted = call('finish').submitted_copies;
        assert.deepEqual(submitted.map(buffer => [buffer.submission, selected(buffer).publication]), [[2, '17'], [2, '19']]);
        assert.equal(submitted[0].pass_records[0].image_draws, 2);
      } else {
        browser.mmltkIntegrationResetScenario();
        f.flushMicrotasks(300);
        assert.equal(call('read'), false);
      }
      assert.deepEqual(writes, [1, 3, 2]);
      assert.deepEqual(messages, [4, ...incoming]);
      assert.equal(maximumIngress, 1, 'held callbacks retain asynchronous receiver progress');
      assert.equal(ingress, 0);
      assert.equal(project.onmessage, receive);
      assert.equal(foreign.onmessage, receive);
      if (end === 'finish') {
        for (const duringReplay of [false, true]) {
          const received = [];
          let alive = true;
          const retire = () => { alive = false; project.onmessage = null; };
          project.onmessage = event => {
            assert.equal(alive, true, 'retired Wasm callback cannot be invoked');
            received.push(event.data[0]);
            if (duringReplay) retire();
          };
          call('start', sources);
          project.send(Uint8Array.of(8));
          for (const value of [9, 10]) {
            project.onmessage(Object.assign(new Incoming(), {currentTarget: project, payload: Uint8Array.of(value)}));
          }
          if (!duringReplay) retire();
          for (const callback of [...timers]) callback();
          f.flushMicrotasks();
          const retired = call('finish');
          assert.equal(retired.instrumentation_error, undefined);
          assert.deepEqual(received, duringReplay ? [9] : []);
          assert.equal(project.onmessage, null);
        }
      }
    }
    assert.equal(restored, true);
    assert.equal(Socket.prototype.send, send);
    assert.equal(Object.getOwnPropertyDescriptor(Incoming.prototype, 'data').get, get);
    assert.equal(timers.size, 0);
  });
}

test('wheel input establishes the target cursor before its pixel delta', t => {
  const f = canvasFixture(t, true);
  const delivered = [];
  f.canvas.dispatchEvent = event => { delivered.push(event); return true; };
  assert.equal(browser.mmltkIntegrationWheel(130, 220, 713, false, true), 1);
  assert.deepEqual(delivered, []);
  f.flushMicrotasks();
  assert.deepEqual(delivered.map(event => event.type), ['pointermove', 'wheel']);
  for (const event of delivered) {
    assert.equal(event.clientX, 130);
    assert.equal(event.clientY, 220);
  }
  assert.equal(delivered[1].deltaY, 713);
  assert.equal(delivered[1].deltaMode, WheelEvent.DOM_DELTA_PIXEL);
  delivered.length = 0;
  assert.equal(browser.mmltkIntegrationWheel(130, 220, -8, true, false), 1);
  f.flushMicrotasks();
  assert.deepEqual(delivered.map(event => event.type), ['pointermove', 'keydown', 'pointermove', 'wheel', 'keyup']);
  assert.equal(delivered[0].clientY, 1);
  assert.equal(delivered[1].key, 'Control');
  assert.deepEqual([delivered[2].clientX, delivered[2].clientY], [130, 220]);
  assert.equal(delivered[3].ctrlKey, true);
  assert.equal(delivered[3].deltaMode, WheelEvent.DOM_DELTA_LINE);
  assert.equal(delivered[4].ctrlKey, false);
});

test('trusted inspector wheels use the held Gecko modifiers through release', async t => {
  const f = canvasFixture(t);
  f.install('JSWindowActorChild', class {});
  f.install('Ci', {nsITextInputProcessor: {KEY_NON_PRINTABLE_KEY: 1}});
  const {MmltkInspectorChild} = await import('../src/gui_inspector_actor.sys.mjs');
  const masks = [], listeners = new Set();
  let trusted = true;
  const utils = {MODIFIER_CONTROL: 2, MODIFIER_SHIFT: 1, MODIFIER_ALT: 4, MODIFIER_META: 8,
    sendWheelEvent(...args) {
      masks.push(args[6]);
      for (const wheel of listeners) wheel({isTrusted: trusted, ctrlKey: !!(args[6] & 2)});
    }};
  const actor = new MmltkInspectorChild();
  actor.contentWindow = {windowUtils: utils, KeyboardEvent, requestAnimationFrame: callback => callback(),
    innerWidth: 1020, innerHeight: 768, devicePixelRatio: 1, visualViewport: {scale: 1},
    addEventListener: (_, fn) => listeners.add(fn), removeEventListener: (_, fn) => listeners.delete(fn)};
  actor.owner = 'studio';
  actor.tip = {keydown() {}, keyup() {}};
  const wheel = {type: 'scroll', x: 40, y: 20, deltaX: 0, deltaY: -80};
  const keys = ['\uE009', '\uE008', '\uE00A', '\uE03D'];
  await actor.receiveMessage({name: 'actions', data: {owner: 'studio', actions: [
    {type: 'key', actions: [{type: 'pause'}, ...keys.map(value => ({type: 'keyDown', value})),
      {type: 'keyUp', value: keys[0]}]},
    {type: 'wheel', actions: Array(6).fill(wheel)},
  ]}});
  await actor.receiveMessage({name: 'release', data: {owner: 'studio'}});
  await actor.receiveMessage({name: 'actions', data: {owner: 'studio', actions: [{type: 'wheel', actions: [wheel]}]}});
  assert.deepEqual(masks, [0, 2, 3, 7, 15, 13, 0]);
  const verify = () => actor.receiveMessage({name:'actions', data:{owner:'studio', verifyWheel:false,
    actions:[{type:'wheel', actions:[wheel]}]}});
  await verify();
  assert.equal(listeners.size, 0);
  trusted = false;
  await assert.rejects(verify(), /Trusted wheel/);
  assert.equal(listeners.size, 0);
});

test('ordinary execution constructs neither owner and schedules no input or probe work', t => {
  const f = canvasFixture(t, false, false);
  assert.equal(browser.mmltkIntegrationCompileResize(0, 1, 2, true), false);
  assert.equal(browser.mmltkIntegrationCompileResize(0, 1, 3, false), false);
  browser.mmltkIntegrationExpectInitialAtlas();
  browser.mmltkIntegrationDriverDraw(gallery, 7, 11);
  browser.mmltkIntegrationReceipt(gallery, 'unused', 7, 11);
  assert.equal(browser.mmltkIntegrationProbe(gallery), undefined);
  assert.equal(browser.mmltkIntegrationClickAfterSurfaceDraw(10, 20, gallery, 7, false), 0);
  browser.mmltkIntegrationRenderedStyle('unused', 'unused', 0, 0, 0, 1, 10, 10);
  browser.mmltkIntegrationDatasetPixels(200, null, null, null, null, 1, '', null,
    () => assert.fail('disabled Dataset capture must collect nothing'));
  assert.deepEqual(f.microtasks, []);
  assert.deepEqual(f.frames, []);
  assert.deepEqual(f.events, []);
  assertQuiet(f);
});

for (const expected of [false, true]) {
  test(`initial gallery input guard belongs to its requesting scenario: ${expected}`, t => {
    const f = canvasFixture(t, true);
    if (expected) browser.mmltkIntegrationExpectInitialAtlas();
    f.input('pointerdown'); // The Open click precedes accepted submission.
    const failures = () => f.reports.filter(record => record.event === 'integration.failure').length;
    assert.equal(failures(), 0);
    browser.mmltkIntegrationReport('integration.explore_open_submission', '', 'submitted', 0, 0, 0, 0);
    f.input('keydown');
    assert.equal(failures(), Number(expected));
    browser.mmltkIntegrationReport('integration.initial_atlas_complete', gallery, 'no-input-canvas-pixels', 1, 1, 1, 1);
    f.input('keydown');
    assert.equal(failures(), Number(expected));
    browser.mmltkIntegrationResetScenario();
    browser.mmltkIntegrationReport('integration.explore_open_submission', '', 'submitted', 0, 0, 0, 0);
    f.input('keydown');
    assert.equal(failures(), Number(expected));
  });
}

test('quiet draw-conditioned input uses direct readiness, once, independently of diagnostics', t => {
  const f = canvasFixture(t);
  assert.equal(browser.mmltkIntegrationClickAfterSurfaceDraw(10, 20, gallery, 7, false), 1);
  browser.mmltkIntegrationDriverDraw(detail, 7, 11);
  browser.mmltkIntegrationDriverDraw(gallery, 8, 12);
  f.flushMicrotasks();
  assert.deepEqual(f.events, []);
  browser.mmltkIntegrationDriverDraw(gallery, 7, 11);
  browser.mmltkIntegrationDriverDraw(gallery, 7n, 11n);
  assert.equal(f.microtasks.length, 1);
  f.flushMicrotasks();
  assert.deepEqual(f.events, ['pointermove', 'pointerdown', 'pointerup']);
  browser.mmltkIntegrationDriverDraw(gallery, 7, 11);
  f.flushMicrotasks();
  assert.equal(f.events.length, 3);
  // An already completed matching draw can also release a newly armed request.
  assert.equal(browser.mmltkIntegrationClickAfterSurfaceDraw(10, 20, gallery, 6, true), 1);
  f.flushMicrotasks();
  assert.equal(f.events.length, 6);
  assertQuiet(f);
});

test('draw-conditioned input admits positive revisions and dispatches on the latest matching draw', t => {
  const f = canvasFixture(t, true);
  const click = revision => browser.mmltkIntegrationClickAfterSurfaceDraw(10, 20, gallery, revision, true);
  for (const invalid of [0, 0n, -1, -1n, 1.5, Infinity, Number(largeSource), '7']) {
    assert.equal(click(invalid), 0);
  }
  const max = (1n << 64n) - 1n;
  assert.equal(click(largeSource), 1);
  assert.equal(click(max + 1n), 0);
  browser.mmltkIntegrationDriverDraw(gallery, Number(largeSource + 2n), largePresentation);
  browser.mmltkIntegrationDriverDraw(gallery, largeSource, Number(largePresentation));
  browser.mmltkIntegrationDriverDraw(gallery, max + 1n, largePresentation);
  browser.mmltkIntegrationDriverDraw(gallery, largeSource, max + 1n);
  f.flushMicrotasks();
  assert.deepEqual(f.events, []);
  browser.mmltkIntegrationDriverDraw(gallery, largeSource - 1n, largePresentation);
  f.flushMicrotasks();
  assert.deepEqual(f.events, []);

  browser.mmltkIntegrationDriverDraw(gallery, largeSource, largePresentation - 1n);
  browser.mmltkIntegrationDriverDraw(gallery, largeSource, largePresentation);
  assert.equal(f.microtasks.length, 2);
  f.microtasks.shift()(); // The previous presentation was replaced before dispatch.
  assert.deepEqual(f.events, []);
  f.flushMicrotasks();
  assert.deepEqual(f.events, ['pointermove', 'pointerdown', 'pointerup']);
  assert.deepEqual(f.reports.map(record => record.event),
    ['integration.surface_click_dispatched', 'integration.pointer_delivered']);
  assert.equal(f.reports[0].a, String(largeSource));
  assert.equal(f.reports[0].b, String(largePresentation));

  assert.equal(click(largeSource - 1n), 1); // The submitted newer source also satisfies the request.
  f.flushMicrotasks();
  assert.deepEqual(f.events.slice(3), ['pointermove', 'pointerdown', 'pointerup']);
  assert.equal(click(max), 1);
  browser.mmltkIntegrationDriverDraw(gallery, max, max);
  f.flushMicrotasks();
  const dispatched = f.reports.filter(record => record.event === 'integration.surface_click_dispatched');
  assert.equal(dispatched.length, 3);
  assert.deepEqual([dispatched.at(-1).a, dispatched.at(-1).b], [String(max), String(max)]);
  browser.mmltkIntegrationReport('integration.surface_geometry', gallery, 'shader-viewport',
    largePresentation, largeSource, 640.5, 320.25);
  const {a, b, c, d} = f.reports.at(-1);
  assert.deepEqual([a, b, c, d], [String(largePresentation), String(largeSource), '640.5', '320.25']);
});

test('quiet pressure gesture preserves its ordered terminal edge without diagnostic collection', t => {
  const f = canvasFixture(t);
  for (const steps of [0, 257, Infinity, 1.5]) {
    assert.equal(browser.mmltkIntegrationAnnotationPointer(0, 0, 100, 100, .1, .1, .9, .9, false, steps), 0);
  }
  assert.equal(browser.mmltkIntegrationAnnotationPointer(0, 0, 100, 100, .1, .1, .9, .9, false, 160), 1);
  f.flushMicrotasks();
  assert.equal(f.events.length, 163);
  assert.deepEqual(f.events.slice(0, 2), ['pointermove', 'pointerdown']);
  assert.ok(f.events.slice(2, -1).every(event => event === 'pointermove'));
  assert.equal(f.events.at(-1), 'pointerup');
  assertQuiet(f);
});

test('quiet reset retires both armed and queued input without touching replacement input', t => {
  const f = canvasFixture(t);
  browser.mmltkIntegrationClickAfterSurfaceDraw(10, 20, gallery, 7, false);
  browser.mmltkIntegrationResetScenario();
  browser.mmltkIntegrationDriverDraw(gallery, 7, 11);
  f.flushMicrotasks();
  assert.deepEqual(f.events, []);
  browser.mmltkIntegrationClickAfterSurfaceDraw(10, 20, gallery, 7, false);
  assert.equal(f.microtasks.length, 1);
  browser.mmltkIntegrationResetScenario();
  browser.mmltkIntegrationClickAfterSurfaceDraw(30, 40, gallery, 8, false);
  browser.mmltkIntegrationDriverDraw(gallery, 8, 12);
  f.flushMicrotasks();
  assert.deepEqual(f.events, ['pointermove', 'pointerdown', 'pointerup']);
  assertQuiet(f);
});

const upscalePalette = [192, 95, 54, 255, 201, 94, 53, 255];
test('method completion matches the selected tint or an explicit hover color independently of the image checksum', t => {
  const f = canvasFixture(t, true);
  const results = [];
  browser.mmltkIntegrationReceipt(detail, 'current', 7, 11);
  const selected = upscalePalette.slice(0, 4);
  for (const [fill, palette] of [[selected, selected], [upscalePalette.slice(4), upscalePalette], [[10, 80, 200, 255], selected]]) {
    const colors = Uint8Array.from(palette);
    f.sampling.pixel = x => x === 0 ? [43, 59, 61, 255] : fill;
    browser.mmltkIntegrationUpscalePixels(browser.mmltkIntegrationProbe(detail), [0, 0, 8, 8],
      [130, 24, 64, 40], colors, 7, 11, (...values) => results.push(values));
    colors.fill(0);
    f.flushFrames();
  }
  assert.deepEqual(results.map(result => result[2]), [256, 256, 0]);
  assert.ok(results.every(([outcome, checksum]) => outcome === 'observed' && checksum > 0 && checksum === results[0][1]));
});

test('tool evidence requires the panel fill and the capability glyph on the same button', t => {
  const f = canvasFixture(t, true), results = [];
  browser.mmltkIntegrationReceipt(workspace, 'current', 7, 11);
  const panel = [80, 50, 12, 255], ink = [50, 80, 145, 255];
  for (const [background, glyph] of [[panel, ink], [ink, panel], [panel, panel], [panel, [90, 90, 90, 255]]]) {
    f.sampling.raster = x => x === 18 ? glyph : background;
    browser.mmltkIntegrationAnnotationSwatch(browser.mmltkIntegrationProbe(workspace), [0, 0, 20, 8],
      [80, 50, 12, 50, 80, 145], 'tool', 'enabled', true, (...values) => results.push(values));
    f.flushFrames();
  }
  assert.deepEqual(results, [['observed', 1, 1], ['observed', 1, 0], ['observed', 1, 0], ['observed', 1, 0]]);
});

test('scratch controls expose each checkbox and button role using the active palette', t => {
  const f = canvasFixture(t, true);
  const controls = ['train.model.from_scratch', 'train.model.custom_weights', 'train.model.resume'];
  const palette = [
    [136, 58, 12], [170, 80, 56], [34, 22, 15], [247, 241, 211],
    [12, 21, 35], [96, 91, 82], [112, 54, 35], [246, 201, 131],
  ].map(rgb => [...rgb, 255]);
  for (const stage of [0, 1, 2, 3]) for (const [index, control] of controls.entries()) {
    const [first, second] = [[3, stage === 1 ? 0 : 1], [2, 3], stage < 2 ? [4, 5] : [6, 7]][index];
    for (const valid of [true, false]) {
      const results = [], roles = Uint8Array.from(palette.flat());
      f.sampling.raster = x => palette[x < 40 || !valid ? first : second];
      browser.mmltkIntegrationScratchPixels(control, [20, 30, 24, 12], roles, stage, index, (...values) => results.push(values));
      roles.fill(0);
      f.flushFrames();
      assert.equal(results.length, 1);
      assert.equal(results[0][0], valid ? 'observed' : 'failed', [stage, index, valid].join('/'));
    }
  }
});

test('missing physical receipts fail closed before scheduling or sampling', t => {
  const f = canvasFixture(t, true);
  const results = [];
  const completed = (...values) => results.push(values);
  browser.mmltkIntegrationAtlasPixels(browser.mmltkIntegrationProbe(gallery), [0, 0, 8, 8], [0], '{}', 7, 11, completed);
  browser.mmltkIntegrationAtlasComposition(browser.mmltkIntegrationProbe(gallery), [0, 0, 1, 1, 64, 64, 64, 255, 4, 0], [], '{}', 7, 11, 1, completed);
  browser.mmltkIntegrationUpscalePixels(browser.mmltkIntegrationProbe(detail), [0, 0, 8, 8], [0, 0, 8, 8], upscalePalette, 7, 11, completed);
  browser.mmltkIntegrationAnnotationSwatch(browser.mmltkIntegrationProbe(workspace), [0, 0, 8, 8], [64, 64, 64], 'tool', '', false, completed);
  browser.mmltkIntegrationAnnotationPixels(browser.mmltkIntegrationProbe(workspace), [0, 0, 8, 8], [8, 8], [4, 4, 64, 64, 64, 0, 1], 7, 11, completed);
  browser.mmltkIntegrationBoundaryPixels([0, 0, 1, 1, 0, 1], '{}', gallery, 7, 11);
  assert.deepEqual(results, [['invalidated', 0, 0], ['invalidated', 0, 0], ['invalidated', 0, 0], ['invalidated', 0, 0], ['invalidated', 0, 0]]);
  assert.equal(f.allocations.scratch, 0);
  assert.equal(f.allocations.reads, 0);
  assert.deepEqual(f.frames, []);
  assert.deepEqual(f.events, []);
  browser.mmltkIntegrationResetScenario();
  assert.equal(results.length, 5, 'all once callbacks have already retired');
});

for (const source of [7, largeSource]) test(`same-frame geometry change rejects old pixel work and admits the replacement, revision=${source}`, t => {
  const f = canvasFixture(t, true);
  const presentation = typeof source === 'bigint' ? largePresentation : 11;
  const results = [];
  const pixels = (selectedSource = source, selectedPresentation = presentation) => browser.mmltkIntegrationAtlasPixels(
    browser.mmltkIntegrationProbe(gallery), [0, 0, 8, 8], [0], '{}', selectedSource, selectedPresentation, (...values) => results.push(values));
  browser.mmltkIntegrationReceipt(gallery, 'geometry-A', source, presentation);
  pixels();
  browser.mmltkIntegrationReceipt(gallery, 'geometry-B', source, presentation);
  pixels();
  f.flushFrames();
  assert.deepEqual(results, [['invalidated', 0, 0], ['observed', 1, 1]]);
  assert.equal(f.allocations.reads, 1);
  const evidence = f.reports.find(record => record.event === 'integration.atlas_canvas_sample');
  assert.equal(evidence.a, String(source));
  assert.equal(evidence.b, String(presentation));
  for (const [wrongSource, wrongPresentation] of [
    [BigInt(source) - 1n, presentation], [BigInt(source) + 1n, presentation],
    [source, BigInt(presentation) - 1n], [source, BigInt(presentation) + 1n],
  ]) {
    pixels(wrongSource, wrongPresentation);
    f.flushFrames();
    assert.deepEqual(results.at(-1), ['invalidated', 0, 0]);
    assert.equal(f.allocations.reads, 1, 'adjacent revisions never sample the accepted image');
  }
  pixels();
  f.css.x = 17;
  f.flushFrames();
  assert.deepEqual(results.at(-1), ['invalidated', 0, 0]);
  assert.equal(f.allocations.reads, 1, 'canvas geometry is also part of the captured receipt');
});

for (const [stage, mismatchEvent, failure] of [
  ['keypoint-predict', 'integration.keypoint.pixel_mismatch', 'completed skeleton pixels disagree with paired native coordinates/colors'],
  ['live-import-clean', 'integration.keypoint.clean_import_mismatch', 'removed Live object left burned analysis pixels'],
]) test(`keypoint mismatch preserves the submitted revisions and sampled pixel evidence for ${stage}`, t => {
  const f = canvasFixture(t, true), outcomes = [];
  const region = [0, 0, 30, 40], observed = [64, 64, 64, 255];
  f.sampling.pixel = (x, y) => x === 4 && y === 6 ? [16, 24, 64, 255] : observed;
  browser.mmltkIntegrationReceipt(workspace, 'paired-image', largeSource, largePresentation);
  browser.mmltkIntegrationKeypointPixels(browser.mmltkIntegrationProbe(workspace), largeSource, largePresentation,
    [4, 6, 16, 24, 64, 0, 0, 19, 23, 255, 0, 0, 4, 1], region, false, true, stage, [],
    (...values) => outcomes.push(values));
  f.flushFrames();
  assert.deepEqual(outcomes, [['failed', 0, 0]]);
  assert.deepEqual(f.reports.map(record => record.event), [mismatchEvent, 'integration.keypoint.failed']);
  const [mismatch, failed] = f.reports;
  assert.equal(failed.detail, `Error: ${failure}`);
  assert.equal(mismatch.sampled, 2);
  assert.equal(mismatch.matched, 1);
  if (stage === 'live-import-clean') {
    assert.deepEqual(mismatch.mismatches, [{index:1, point:[19,23], observed}]);
  } else {
    assert.deepEqual(mismatch.region, region);
    assert.deepEqual(mismatch.mismatches, [{index:1, point:[19,23], expected:[255,0,0], tolerance:4,
      search:[18,22,3,3], nearest:observed, difference:191}]);
  }
  for (const line of f.lines) {
    assert.ok(line.includes(`"source":${largeSource},`));
    assert.ok(line.includes(`"presentation":${largePresentation},`));
  }
});

test('reset settles nested callbacks once and obsolete work cannot clear replacement probes', t => {
  const f = canvasFixture(t, true);
  const old = [], current = [];
  browser.mmltkIntegrationReceipt(gallery, 'old', 7, 11);
  browser.mmltkIntegrationReceipt(detail, 'old', 7, 11);
  browser.mmltkIntegrationReceipt(workspace, 'old', 7, 11);
  const points = [0, 0, 1, 1, 64, 64, 64, 255, 4, 0];
  const composition = completed => browser.mmltkIntegrationAtlasComposition(browser.mmltkIntegrationProbe(gallery), points, [], '{}', 7, 11, 1, completed);
  composition((...values) => old.push(values));
  browser.mmltkIntegrationUpscalePixels(browser.mmltkIntegrationProbe(detail), [0, 0, 8, 8], [0, 0, 8, 8], upscalePalette, 7, 11, (...values) => old.push(values));
  browser.mmltkIntegrationAnnotationSwatch(browser.mmltkIntegrationProbe(workspace), [0, 0, 8, 8], [64, 64, 64], 'tool', '', false, (...values) => old.push(values));
  browser.mmltkIntegrationBoundaryPixels([0, 0, 1, 1, 0, 1], '{}', gallery, 7, 11);
  browser.mmltkIntegrationResetScenario();
  assert.deepEqual(old, [['invalidated', 0, 0], ['invalidated', 0, 0], ['invalidated', 0, 0]]);
  browser.mmltkIntegrationReceipt(gallery, 'new', 7, 11);
  composition((...values) => current.push(values));
  browser.mmltkIntegrationBoundaryPixels([0, 0, 1, 1, 0, 1], '{}', gallery, 7, 11);
  f.flushFrames();
  assert.deepEqual(old, [['invalidated', 0, 0], ['invalidated', 0, 0], ['invalidated', 0, 0]]);
  assert.deepEqual(current, [['observed', 1, 1]]);
  assert.equal(f.allocations.reads, 2);
  assert.equal(f.reports.filter(record => record.event === 'iced.surface.canvas_pixel').length, 1);
});

test('diagnostic replacement preserves pending probes and does not cancel quiet driver input', t => {
  const f = canvasFixture(t, true);
  const old = [], current = [];
  const points = [0, 0, 1, 1, 64, 64, 64, 255, 4, 0];
  const composition = completed => browser.mmltkIntegrationAtlasComposition(browser.mmltkIntegrationProbe(gallery), points, [], '{}', largeSource, largePresentation, 1, completed);
  browser.mmltkIntegrationReceipt(gallery, 'old', largeSource, largePresentation);
  composition((...values) => old.push(values));
  browser.mmltkIntegrationBoundaryPixels([0, 0, 1, 1, 0, 1], '{}', gallery, largeSource, largePresentation);
  browser.mmltkIntegrationClickAfterSurfaceDraw(10, 20, gallery, 7, false);
  browser.mmltkIntegrationDriverDraw(gallery, 7, 11);
  const presentations = [];
  browser.mmltkIntegrationPresentationSettled(value => presentations.push(value));
  browser.mmltkIntegrationInitialize(false);
  assert.deepEqual(old, [['invalidated', 0, 0]]);
  f.flushMicrotasks();
  assert.deepEqual(f.events, ['pointermove', 'pointerdown', 'pointerup']);
  assert.deepEqual(f.reports, []);
  browser.mmltkIntegrationPresentationSettled(value => presentations.push(value));
  f.flushFrames();
  assert.deepEqual(presentations, ['observed', 'observed']);
  browser.mmltkIntegrationInitialize(true);
  browser.mmltkIntegrationReceipt(gallery, 'new', largeSource, largePresentation);
  composition((...values) => current.push(values));
  browser.mmltkIntegrationBoundaryPixels([0, 0, 1, 1, 0, 1], '{}', gallery, largeSource, largePresentation);
  f.flushFrames();
  assert.deepEqual(old, [['invalidated', 0, 0]]);
  assert.deepEqual(current, [['observed', 1, 1]]);
  assert.equal(f.allocations.reads, 2);
  assert.equal(f.reports.filter(record => record.event === 'iced.surface.canvas_pixel').length, 1);
});

const probeCalls = [
  [gallery, (callback, source, presentation) => browser.mmltkIntegrationAtlasPixels(browser.mmltkIntegrationProbe(gallery), [0, 0, 8, 8], [0], '{}', source, presentation, callback)],
  [gallery, (callback, source, presentation) => browser.mmltkIntegrationAtlasComposition(browser.mmltkIntegrationProbe(gallery), [0, 0, 1, 1, 64, 64, 64, 255, 4, 0], [], '{}', source, presentation, 4, callback)],
  [workspace, callback => browser.mmltkIntegrationAnnotationSwatch(browser.mmltkIntegrationProbe(workspace), [0, 0, 8, 8], [64, 64, 64], 'tool', '', false, callback)],
  [workspace, (callback, source, presentation) => browser.mmltkIntegrationAnnotationPixels(browser.mmltkIntegrationProbe(workspace), [0, 0, 8, 8], [8, 8], [4, 4, 64, 64, 64, 0, 1], source, presentation, callback)],
  [detail, (callback, source, presentation) => browser.mmltkIntegrationUpscalePixels(browser.mmltkIntegrationProbe(detail), [0, 0, 8, 8], [0, 0, 8, 8], upscalePalette, source, presentation, callback)],
];

for (const [index, [control, probe]] of probeCalls.entries()) {
  const sample = callback => probe(callback, 7, 11);
  for (const geometry of ['css', 'backing', 'canvas']) {
    test(`probe ${index}: ${geometry} replacement before a new Rust draw invalidates, then resamples`, t => {
      const f = canvasFixture(t, true), results = [];
      browser.mmltkIntegrationReceipt(control, 'physical-A', 7, 11);
      if (geometry === 'css') f.css.width += 20;
      else if (geometry === 'backing') f.canvas.width += 20;
      else document.querySelector = () => ({...f.canvas});
      sample((...values) => results.push(values));
      f.flushFrames();
      assert.deepEqual(results, [['invalidated', 0, 0]]);
      assert.equal(f.allocations.reads, 0);
      if (geometry === 'canvas') {
        const replacement = {...f.canvas};
        document.querySelector = () => replacement;
      }
      // Same Rust frame and geometry key can draw on a replaced CSS/backing canvas.
      browser.mmltkIntegrationReceipt(control, 'physical-A', 7, 11);
      sample((...values) => results.push(values));
      f.flushFrames();
      assert.equal(results[1][0], 'observed');
      assert.ok(f.allocations.reads > 0);
      browser.mmltkIntegrationResetScenario();
      f.flushFrames();
      assert.equal(results.length, 2);
    });
  }

  if (index !== 3) {
    test(`probe ${index}: geometry replacement between queued frames settles only its own work`, t => {
      const f = canvasFixture(t, true), old = [], current = [];
      browser.mmltkIntegrationReceipt(control, 'current-frame', 7, 11);
      sample((...values) => old.push(values));
      f.css.width += 20;
      browser.mmltkIntegrationReceipt(control, 'current-frame', 7, 11);
      sample((...values) => current.push(values));
      f.flushFrames();
      assert.deepEqual(old, [['invalidated', 0, 0]]);
      assert.equal(current.length, 1);
      assert.equal(current[0][0], 'observed');
      browser.mmltkIntegrationResetScenario();
      f.flushFrames();
      assert.equal(old.length, 1);
      assert.equal(current.length, 1);
    });
  }

  test(`probe ${index}: pixel reader exceptions settle as failures once`, t => {
    const f = canvasFixture(t, true), results = [];
    browser.mmltkIntegrationReceipt(control, 'current', 7, 11);
    f.sampling.error = new Error('reader unavailable');
    sample((...values) => results.push(values));
    f.flushFrames();
    assert.deepEqual(results, [['failed', 0, 0]]);
    assert.equal(f.reports.filter(record => record.event === 'integration.failure').length, 1);
    browser.mmltkIntegrationResetScenario();
    assert.equal(results.length, 1);
  });

  test(`probe ${index}: current black pixels remain measured failure evidence`, t => {
    const f = canvasFixture(t, true), results = [];
    browser.mmltkIntegrationReceipt(control, 'current', largeSource, largePresentation);
    f.sampling.pixel = () => [0, 0, 0, 255];
    probe((...values) => results.push(values), largeSource, largePresentation);
    f.flushFrames();
    assert.equal(results.length, 1);
    assert.equal(results[0][0], 'observed');
    assert.equal(results[0][2], 0);
    if (control === detail) assert.equal(results[0][1], 0, 'black Upscale image has a failed checksum');
  });
}

test('named image admissions reject mismatched controls and revisions before copying borrowed data', t => {
  const f = canvasFixture(t, true), results = [];
  const done = (...values) => results.push(values);
  for (const control of [gallery, workspace]) {
    browser.mmltkIntegrationReceipt(control, 'current', largeSource, largePresentation);
  }
  const receipt = browser.mmltkIntegrationProbe(workspace);
  const borrowed = {length: 0, slice() { assert.fail('unexpected copy'); }, [Symbol.iterator]() { assert.fail('unexpected iteration'); }};
  browser.mmltkIntegrationAtlasPixels(receipt, borrowed, borrowed, '{}', largeSource, largePresentation, done);
  browser.mmltkIntegrationAnnotationPixels(receipt, borrowed, borrowed, borrowed, largeSource, largePresentation - 1n, done);
  for (const control of [gallery, detail]) {
    browser.mmltkIntegrationWorkflowPixels(control, borrowed, false, borrowed,
      largeSource + 1n, largePresentation, -1, 0, borrowed, done, borrowed, borrowed, false, borrowed);
  }
  assert.deepEqual(results, Array(4).fill(['invalidated', 0, 0]));
  assert.deepEqual(f.frames, []);
  assert.equal(f.allocations.reads, 0);
});

test('driver retirement settles deferred image probes and releases their slots on the same draw', t => {
  const f = canvasFixture(t, true), results = [];
  browser.mmltkIntegrationReceipt(gallery, 'retained', 7, 11);
  browser.mmltkIntegrationReceipt(workspace, 'retained', 7, 11);
  const receipt = browser.mmltkIntegrationProbe(gallery);
  const image = browser.mmltkIntegrationProbe(workspace);
  const done = outcome => results.push(outcome);
  const submit = () => {
    browser.mmltkIntegrationAtlasComposition(receipt, [0, 0, 1, 1, 64, 64, 64, 255, 4, 0], [], '{}', 7, 11, 1, done);
    browser.mmltkIntegrationBoundaryPixels([0, 0, 1, 1, 0, 1], '{}', gallery, 7, 11);
  };
  browser.mmltkIntegrationAnnotationSwatch(image, [0, 0, 8, 8], [64, 64, 64], 'tool', '', false, done);
  f.frames.shift()();
  submit();
  browser.mmltkIntegrationDriver(false);
  assert.deepEqual(results, ['invalidated', 'invalidated']);
  const before = f.events.length;
  browser.mmltkIntegrationAnnotationSwatch(image, null, null, 'tool', '', false, done);
  browser.mmltkIntegrationBoundaryPixels(null, '{}', gallery, 7, 11);
  assert.equal(f.events.length, before);
  f.flushFrames();
  assert.deepEqual(results, ['invalidated', 'invalidated', 'invalidated']);
  assert.equal(f.allocations.reads, 0);
  browser.mmltkIntegrationAnnotationPixels(image, [0, 0, 8, 8], [8, 8], [4, 4, 64, 64, 64, 0, 1], 7, 11, done);
  assert.equal(results.at(-1), 'observed');
  const reads = f.allocations.reads;
  browser.mmltkIntegrationDriver(true);
  submit();
  f.flushFrames();
  browser.mmltkIntegrationInitialize(false);
  assert.deepEqual(results, ['invalidated', 'invalidated', 'invalidated', 'observed', 'observed']);
  assert.equal(f.allocations.reads, reads + 2);
});

test('composition settles a duplicate once and retains a reentrant replacement', t => {
  const f = canvasFixture(t, true), results = [];
  const sample = callback => browser.mmltkIntegrationAtlasComposition(browser.mmltkIntegrationProbe(gallery),
    [0, 0, 1, 1, 64, 64, 64, 255, 4, 0], [], '{}', 7, 11, 1, callback);
  const record = status => results.push(status);
  browser.mmltkIntegrationReceipt(gallery, 'original', 7, 11);
  sample(status => {
    record(status);
    browser.mmltkIntegrationResetScenario();
    browser.mmltkIntegrationReceipt(gallery, 'replacement', 7, 11);
    sample(record);
  });
  sample(record);
  f.flushFrames();
  assert.deepEqual(results, ['invalidated', 'observed', 'observed']);
  assert.equal(f.allocations.reads, 2);
});

test('composition adapter failure is not invalidation or partial observation', t => {
  const f = canvasFixture(t, true), results = [];
  browser.mmltkIntegrationReceipt(gallery, 'current', 7, 11);
  browser.mmltkIntegrationAtlasComposition(browser.mmltkIntegrationProbe(gallery), [0, 0, 1, 1, 64, 64, 64, 255, 4, 0], [], 'invalid-json', 7, 11, 4,
    (...values) => results.push(values));
  f.flushFrames();
  assert.deepEqual(results, [['failed', 0, 0]]);
});

for (const columns of [4, 10]) {
  for (const dpi of [1, 1.5]) {
    test(`composition bounds the grid with clean neighbors: ${columns} columns at DPI ${dpi}`, t => {
      const f = canvasFixture(t, true), results = [];
      const width = 800 * dpi, cell = width / columns, y = cell / 2;
      f.canvas.width = width;
      f.canvas.height = width;
      browser.mmltkIntegrationReceipt(gallery, 'grid', 7, 11);
      const clean = [48, 80, 112, 255], black = [0, 0, 0, 255], white = [255, 255, 255, 255];
      // Independently specified raster strips: left/top outer edges and the first interior
      // edge. Rust's actual sample builder is checked against these positions in
      // the existing native browser-app fixtures; this is not a CPU shader model.
      const strips = [
        [0, false, [black, white, black, clean]],
        [cell - 2, false, [clean, black, white, black, clean]],
        [0, true, [black, white, black, clean]],
      ];
      const raster = new Map(), points = [];
      for (const [start, horizontal, colors] of strips) {
        for (const [offset, color] of colors.entries()) {
          const screenX = horizontal ? cell * 1.5 : start + offset + 0.5;
          const screenY = horizontal ? start + offset + 0.5 : y;
          raster.set(`${Math.floor(screenX)},${Math.floor(screenY)}`, color);
          points.push(screenX, screenY, screenX, screenY, ...color, 4, 0);
        }
      }
      f.sampling.pixel = (x, y) => raster.get(`${x},${y}`) ?? clean;
      const sample = () => browser.mmltkIntegrationAtlasComposition(browser.mmltkIntegrationProbe(gallery), points, [], '{}', 7, 11, columns,
        (...values) => results.push(values));
      sample();
      f.flushFrames();
      assert.deepEqual(results, [['observed', 13, 13]]);
      // A wider black border preserves all nine old samples but destroys every
      // clean neighbor. This independent defect must fail the complete oracle.
      for (const [x, color] of raster) if (color === clean) raster.set(x, black);
      sample();
      f.flushFrames();
      assert.deepEqual(results[1], ['observed', 13, 9]);
      assert.equal(f.allocations.scratch, 1, 'one reusable canvas snapshot');
      assert.equal(f.allocations.copies, 2, 'one WebGPU readback per complete probe batch');
    });
  }
}

test('pre-location canvas requests retain their original geometry across another draw', t => {
  const f = canvasFixture(t, true), results = [];
  browser.mmltkIntegrationReceipt(workspace, 'same-rust-receipt', 7, 11);
  const original = browser.mmltkIntegrationProbe(workspace);
  f.css.x = 17;
  browser.mmltkIntegrationReceipt(workspace, 'same-rust-receipt', 7, 11);
  const current = browser.mmltkIntegrationProbe(workspace);
  const pixels = request => browser.mmltkIntegrationAnnotationPixels(request, [0, 0, 8, 8], [8, 8],
    [4, 4, 64, 64, 64, 0, 1], 7, 11, (...values) => results.push(values));
  f.sampling.raster = x => x === 1 ? [19, 25, 81, 255] : [64, 64, 64, 255];
  const swatch = request => browser.mmltkIntegrationAnnotationSwatch(request, [0, 0, 8, 8], [64, 64, 64, 19, 25, 81],
    'tool', '', true, (...values) => results.push(values));
  pixels(original);
  swatch(original);
  assert.deepEqual(results, [['invalidated', 0, 0], ['invalidated', 0, 0]]);
  assert.equal(f.allocations.reads, 0);
  pixels(current);
  swatch(current);
  f.flushFrames();
  assert.deepEqual(results.slice(2), [['observed', 1, 1], ['observed', 1, 1]]);
  browser.mmltkIntegrationResetScenario();
  f.flushFrames();
  assert.equal(results.length, 4);
});

test('downsampled annotation outlines retain class hue at the shared viewer width', t => {
  const f = canvasFixture(t, true), results = [];
  browser.mmltkIntegrationReceipt(workspace, 'outline', 7, 11);
  const yellow = [255, 255, 0], orange = [255, 80.52631258964539, 0];
  const mask = [183.60000729560852, 82.62000024318695, 98.56424868106842];
  for (const [expected, pixel] of [
    [yellow, [156, 171, 53]], [yellow, [48, 80, 112]],
    [yellow, [156, 53, 171]], [yellow, yellow],
    [orange, [131, 80, 67]], [orange, [90, 80, 89]], [orange, [131, 67, 80]],
    [mask, [110, 81, 106]], [mask, [48, 80, 112]], [[48, 80, 112], [48, 80, 112]],
  ]) {
    f.sampling.pixel = () => [...pixel, 255];
    browser.mmltkIntegrationAnnotationPixels(browser.mmltkIntegrationProbe(workspace),
      [0, 0, 80, 40], [180, 90], [90, 45, ...expected, 24, 2], 7, 11,
      (...values) => results.push(values));
  }
  assert.deepEqual(results.map(result => result[2]), [1, 0, 0, 1, 1, 0, 0, 1, 0, 1]);
  assert.equal(f.allocations.copies, 10);
  assert.deepEqual(f.events, []);
});

for (const source of [7, largeSource - 1n]) test(`held placeholder hover dispatches only the exact source ${source}`, t => {
  const f = canvasFixture(t);
  assert.equal(browser.mmltkIntegrationHoverAfterSurfaceDraw(10, 20, gallery, source), 1);
  browser.mmltkIntegrationDriverDraw(gallery, BigInt(source) - 1n, largePresentation);
  browser.mmltkIntegrationDriverDraw(gallery, BigInt(source) + 1n, largePresentation);
  f.flushMicrotasks();
  assert.deepEqual(f.events, []);
  browser.mmltkIntegrationDriverDraw(gallery, source, largePresentation);
  f.flushMicrotasks();
  assert.deepEqual(f.events, ['pointermove']);
  assertQuiet(f);
});

test('partial atlas sampling reports each exact ready card and reuses canvas storage', t => {
  const f = canvasFixture(t, true);
  const results = [];
  browser.mmltkIntegrationReceipt(gallery, 'partial', 7, 11);
  browser.mmltkIntegrationAtlasPixels(browser.mmltkIntegrationProbe(gallery),
    [0, 0, 8, 8, 10, 10, 4, 4], [3, 9],
    '{"presentation_revision":11,"dataset_identity":10848950138688527399}', 7, 11,
    (...values) => results.push(values));
  f.flushFrames();
  assert.deepEqual(results, [['observed', 2, 2]]);
  const cells = f.reports.filter(record => record.event === 'integration.atlas_ready_cell');
  assert.deepEqual(cells.map(record => record.compiled_index), [3, 9]);
  assert.ok(cells.every(record => record.matched && record.presentation_revision === 11));
  const cellLines = f.lines.filter(line => line.includes('"event":"integration.atlas_ready_cell"'));
  assert.equal(cellLines.length, 2);
  assert.ok(cellLines.every(line => line.includes('"dataset_identity":10848950138688527399')));
  assert.equal(f.allocations.scratch, 1);
  assert.equal(f.allocations.reads, 2);
  assert.deepEqual(f.events, []);
});

test('atlas sampling finds visible image content beyond padding and rejects black tiles', t => {
  const f = canvasFixture(t, true);
  const reads = [];
  f.sampling.pixel = (x, y) => {
    reads.push([x, y]);
    assert.ok(x >= 11 && x + 8 <= 70 && y >= 21 && y + 8 <= 80);
    return y > 60 ? [48, 80, 112, 255] : [0, 0, 0, 255];
  };
  const results = [];
  const sample = () => browser.mmltkIntegrationAtlasPixels(browser.mmltkIntegrationProbe(gallery),
    [10.25, 20.25, 60, 60], [4],
    JSON.stringify({image: [-9.75, 16.25, 100, 100], columns: 1, card_extent: 120,
      preview_x: 20, preview_y: 4, preview_size: 60}), 7, 11,
    (...values) => results.push(values));
  browser.mmltkIntegrationReceipt(gallery, 'clipped-padding', 7, 11);
  sample();
  f.flushFrames();
  assert.deepEqual(results, [['observed', 1, 1]]);
  const cell = f.reports.find(record => record.event === 'integration.atlas_ready_cell');
  assert.equal(cell.canvas_y, reads.at(-1)[1]);
  // The 60 px preview maps to the 120 px source independently of its caption.
  assert.equal(cell.cell_sample_x, (cell.canvas_x + 4.5 - 10.25) * 2000);
  assert.equal(cell.cell_sample_y, (cell.canvas_y + 4.5 - 20.25) * 2000);
  assert.equal(cell.cell_sample_rgba, 0xff705030);
  assert.equal(f.allocations.copies, 1);
  assert.ok(reads.length > 1 && reads.length <= 9);
  f.sampling.pixel = () => [0, 0, 0, 255];
  const before = f.allocations.reads;
  sample();
  f.flushFrames();
  assert.deepEqual(results.at(-1), ['observed', 1, 0]);
  assert.equal(f.allocations.reads - before, 9);
  assert.deepEqual(f.events, []);
});

const fpsValues = [20, 6, 74, 22, 0, 0, 100, 60, 30, .5, 0];
function fpsCapture(results, values = fpsValues, scale = 1) {
  browser.mmltkIntegrationFpsDraw(gallery, values);
  browser.mmltkIntegrationFpsPixels(browser.mmltkIntegrationProbe(gallery), values, scale,
    (...result) => results.push(result));
}

test('FPS product activation without diagnostics collects no geometry or canvas pixels', t => {
  const f = canvasFixture(t, false, false);
  browser.mmltkIntegrationFpsDraw(gallery, fpsValues);
  assert.deepEqual(f.frames, []);
  assertQuiet(f);
});

for (const [dpi, uiScale] of [[1, 1], [1.25, 1.5], [1.5, 1.25], [2, 1.5]]) {
  test(`FPS capture uses actual canvas backing/CSS dimensions at DPI ${dpi} and UI scale ${uiScale}`, t => {
    const f = canvasFixture(t, true);
    f.canvas.width = 640 * dpi; f.canvas.height = 480 * dpi;
    // Deliberately disagree: actual canvas dimensions, not ambient devicePixelRatio, own conversion.
    window.devicePixelRatio = 3;
    browser.mmltkIntegrationReceipt(gallery, 'fps', 7, 11);
    const result = [];
    fpsCapture(result, fpsValues, uiScale);
    assert.equal(f.allocations.reads, 0);
    assert.equal(f.frames.length, 1);
    f.flushFrames();
    const scale = dpi * uiScale;
    const left = Math.ceil(20 * scale), top = Math.ceil(6 * scale);
    const width = Math.floor(94 * scale) - left, height = Math.floor(28 * scale) - top;
    assert.deepEqual(f.sampling.lastRead, [left, top, width, height]);
    assert.equal(result.length, 1);
    assert.equal(result[0][0], 'observed');
    assert.deepEqual(result[0][1], [width, height]);
    assert.ok(result[0][2] instanceof Uint8ClampedArray);
    assert.equal(result[0][2].length, width * height * 4);
    assert.equal(f.allocations.copies, 1);
    assert.equal(f.allocations.reads, 1);
    assert.equal(f.allocations.scratch, 1);
    fpsCapture([], fpsValues, uiScale);
    f.flushFrames();
    assert.equal(f.allocations.scratch, 1, 'scenario scratch storage is reused');
  });
}

for (const change of ['css', 'backing', 'canvas', 'receipt', 'counter', 'sample', 'scenario']) {
  test(`FPS ${change} invalidation discards old capture and rearms current displayed evidence`, t => {
    const f = canvasFixture(t, true);
    browser.mmltkIntegrationReceipt(gallery, 'fps', 7, 11);
    const old = [], current = [];
    fpsCapture(old);
    const values = fpsValues.slice();
    if (change === 'css') f.css.width += 1;
    if (change === 'backing') f.canvas.width += 1;
    if (change === 'canvas') {
      const replacement = {...f.canvas};
      document.querySelector = () => replacement;
    }
    if (change === 'counter') values[0] += .5;
    if (change === 'sample') values[8] += 1;
    if (change === 'scenario') browser.mmltkIntegrationResetScenario();
    browser.mmltkIntegrationReceipt(gallery, change === 'receipt' ? 'new' : 'fps', 7, 11);
    browser.mmltkIntegrationFpsDraw(gallery, values);
    f.flushFrames();
    assert.deepEqual(old, [['invalidated', 0, 0]]);
    assert.equal(f.allocations.reads, 0);
    fpsCapture(current, values);
    f.flushFrames();
    assert.equal(current.length, 1);
    assert.equal(current[0][0], 'observed');
  });
}

test('FPS replacement on the same image has distinct ownership and obsolete finally work is inert', t => {
  const f = canvasFixture(t, true);
  browser.mmltkIntegrationReceipt(gallery, 'same', 7, 11);
  const old = [], current = [];
  fpsCapture(old);
  fpsCapture(current);
  assert.deepEqual(old, [['invalidated', 0, 0]]);
  f.frames.shift()();
  assert.deepEqual(old, [['invalidated', 0, 0]]);
  f.flushFrames();
  assert.equal(current.length, 1);
  assert.equal(current[0][0], 'observed');
  assert.equal(f.allocations.reads, 1);
});

for (const stop of ['reset', 'diagnostics', 'driver']) {
  test(`FPS ${stop} settles a queued once callback and leaves subsequent work inert`, t => {
    const f = canvasFixture(t, true);
    browser.mmltkIntegrationReceipt(gallery, 'fps', 7, 11);
    const result = [];
    fpsCapture(result);
    if (stop === 'reset') browser.mmltkIntegrationResetScenario();
    if (stop === 'diagnostics') browser.mmltkIntegrationInitialize(false);
    if (stop === 'driver') browser.mmltkIntegrationDriver(false);
    assert.deepEqual(result, [[stop === 'driver' ? 'failed' : 'invalidated', 0, 0]]);
    f.flushFrames();
    assert.equal(result.length, 1);
    assert.equal(f.allocations.reads, 0);
  });
}

for (const invalid of ['missing', 'nonfinite', 'scale', 'clipped', 'outside', 'bytes', 'exception']) {
  test(`FPS ${invalid} capture fails once without declaring pixel evidence`, t => {
    const f = canvasFixture(t, true);
    browser.mmltkIntegrationReceipt(gallery, 'fps', 7, 11);
    const values = fpsValues.slice(), result = [];
    if (invalid === 'missing') values.pop();
    if (invalid === 'nonfinite') values[0] = Infinity;
    if (invalid === 'clipped') values[6] = 80;
    if (invalid === 'outside') { values[0] = 700; values[6] = 800; }
    if (invalid === 'bytes') f.sampling.data = new Uint8ClampedArray(3);
    if (invalid === 'exception') f.sampling.error = new Error('canvas read unavailable');
    fpsCapture(result, values, invalid === 'scale' ? NaN : 1);
    f.flushFrames();
    assert.deepEqual(result, [['failed', 0, 0]]);
    browser.mmltkIntegrationResetScenario();
    assert.equal(result.length, 1);
  });
}


test('FPS capture freezes caller data and later canvas changes invalidate the completed receipt', t => {
  const f = canvasFixture(t, true);
  browser.mmltkIntegrationReceipt(gallery, 'fps', 7, 11);
  const values = fpsValues.slice(), results = [];
  browser.mmltkIntegrationFpsDraw(gallery, values);
  const receipt = browser.mmltkIntegrationProbe(gallery);
  browser.mmltkIntegrationFpsPixels(receipt, values, 1, (...result) => results.push(result));
  values[0] = 500;
  f.flushFrames();
  assert.equal(results[0][0], 'observed');
  assert.deepEqual(f.sampling.lastRead, [20, 6, 74, 22]);
  assert.equal(browser.mmltkIntegrationFpsCurrent(receipt, fpsValues), true);
  f.css.width += 1;
  assert.equal(browser.mmltkIntegrationFpsCurrent(receipt, fpsValues), false);
});

for (const finish of ['completion', 'reset', 'disable']) {
  test(`temporary canvas layout restores responsive CSS on ${finish}`, t => {
    const f = canvasFixture(t);
    f.canvas.style.setProperty('width', '100%', 'important');
    f.canvas.style.setProperty('height', '100vh');
    assert.equal(browser.mmltkIntegrationCanvasSize(1500, 600), true);
    assert.equal(browser.mmltkIntegrationCanvasSize(1000, 1020), true);
    assert.equal(f.canvas.style.getPropertyValue('width'), '1000px');
    assert.equal(browser.mmltkIntegrationCanvasSizeSettled(1000, 1020), false);
    f.css.width = f.canvas.width = 1000;
    f.css.height = f.canvas.height = 1020;
    assert.equal(browser.mmltkIntegrationCanvasSizeSettled(1000, 1020), true);
    if (finish === 'reset') browser.mmltkIntegrationResetScenario();
    else if (finish === 'disable') browser.mmltkIntegrationDriver(false);
    else browser.mmltkIntegrationRestoreCanvasSize();
    if (finish === 'completion') {
      f.css.width = 1500;
      f.css.height = 1100;
      assert.equal(browser.mmltkIntegrationCanvasSizeSettled(1000, 1020), false);
      assert.equal(browser.mmltkIntegrationCanvasSizeSettled(1500, 1100), false);
      f.canvas.width = 1500;
      f.canvas.height = 1100;
      assert.equal(browser.mmltkIntegrationCanvasSizeSettled(1500, 1100), true);
    }
    assert.equal(f.canvas.style.getPropertyValue('width'), '100%');
    assert.equal(f.canvas.style.getPropertyPriority('width'), 'important');
    assert.equal(f.canvas.style.getPropertyValue('height'), '100vh');
    assert.equal(f.canvas.style.getPropertyPriority('height'), '');
  });
}

test('inactive canvas sizing has no layout or scheduling effects', t => {
  const f = canvasFixture(t, false, false);
  assert.equal(browser.mmltkIntegrationCanvasSize(1500, 600), false);
  assert.equal(browser.mmltkIntegrationCanvasSizeSettled(1500, 600), false);
  browser.mmltkIntegrationRestoreCanvasSize();
  assert.equal(f.canvas.style.values.size, 0);
  assert.deepEqual(f.frames, []);
  assert.deepEqual(f.events, []);
  assertQuiet(f);
});

test('canvas sizing restores stylesheet-owned dimensions and rejects invalid requests', t => {
  const f = canvasFixture(t);
  assert.equal(browser.mmltkIntegrationCanvasSize(1500, 600), true);
  assert.equal(browser.mmltkIntegrationCanvasSize(NaN, 1000), false);
  assert.equal(f.canvas.style.getPropertyValue('width'), '1500px');
  browser.mmltkIntegrationRestoreCanvasSize();
  assert.equal(f.canvas.style.values.size, 0);
});

test('rendered numeric paste focuses and selects before one ordinary paste shortcut', t => {
  const f = canvasFixture(t, true), completed = [];
  assert.equal(browser.mmltkIntegrationPasteNumber(20, 30, result => completed.push(result)), 1);
  f.flushMicrotasks();
  f.flushFrames();
  assert.deepEqual(completed, [true]);
  assert.deepEqual(f.events.slice(0, 3), ['pointermove', 'pointerdown', 'pointerup']);
  assert.deepEqual(f.keys, [
    ['keydown', 'Control', true], ['keydown', 'a', true], ['keyup', 'a', true], ['keyup', 'Control', false],
    ['keydown', 'Control', true], ['keydown', 'v', true], ['keyup', 'v', true], ['keyup', 'Control', false],
  ]);
  assert.deepEqual(f.reports.filter(record => record.event === 'integration.number_paste').map(record => record.detail),
    ['scheduled', 'focused', 'delivered']);
  browser.mmltkIntegrationCancelNumberEdit();
  f.flushFrames();
  assert.deepEqual(completed, [true]);
  assert.equal(f.canvas.width, 640);
  assert.equal(f.canvas.height, 480);
  assert.equal(f.allocations.reads + f.allocations.copies, 0);
});

test('rendered keyboard entry fills an initially empty profile name', t => {
  const f = canvasFixture(t, true), completed = [], entered = [];
  f.canvas.dispatchEvent = event => { entered.push(event); return true; };
  assert.equal(browser.mmltkIntegrationReplaceNumber(20, 30, 'Live 1', 0, result => completed.push(result)), 1);
  f.flushMicrotasks();
  f.flushFrames();
  assert.deepEqual(completed, [true]);
  assert.deepEqual(entered.filter(event => event.type === 'keydown' && !event.ctrlKey)
    .map(event => [event.key, event.code]),
    [['L', 'KeyL'], ['i', 'KeyI'], ['v', 'KeyV'], ['e', 'KeyE'], [' ', 'Space'], ['1', 'Digit1']]);
});

test('numeric keyboard entry allows a render frame between characters and stops on cancellation', t => {
  const f = canvasFixture(t, true);
  const completed = [];
  browser.mmltkIntegrationReplaceNumber(20, 30, '9999', 20, result => completed.push(result));
  f.flushMicrotasks();
  for (let i = 0; i < 3; i++) f.frames.shift()();
  const characters = () => f.keys.filter(([type, key]) => type === 'keydown' && key === '9');
  for (let count = 1; count <= 2; count++) {
    f.frames.shift()();
    assert.equal(characters().length, count);
  }
  browser.mmltkIntegrationCancelNumberEdit();
  f.flushFrames();
  assert.equal(characters().length, 2);
  assert.deepEqual(completed, [false]);
  assert.equal(f.reports.some(record => record.detail === 'keyboard'), false);
  browser.mmltkIntegrationReplaceNumber(20, 30, '9999', 20, result => completed.push(result));
  f.flushMicrotasks();
  f.flushFrames();
  assert.equal(characters().length, 6);
  assert.equal(f.reports.filter(record => record.detail === 'keyboard').length, 1);
  assert.deepEqual(completed, [false, true]);
});

for (const finish of ['cancel', 'reset', 'disable']) {
  for (const begun of [false, true]) {
    test(`numeric paste settles once on ${finish} with begun=${begun}`, t => {
      const f = canvasFixture(t), completed = [];
      browser.mmltkIntegrationPasteNumber(20, 30, result => completed.push(result));
      if (begun) { f.flushMicrotasks(); f.frames.shift()(); }
      if (finish === 'reset') browser.mmltkIntegrationResetScenario();
      else if (finish === 'disable') browser.mmltkIntegrationDriver(false);
      else browser.mmltkIntegrationCancelNumberEdit();
      const count = f.keys.length;
      f.flushMicrotasks();
      f.flushFrames();
      assert.deepEqual(completed, [false]);
      assert.equal(f.keys.length, count, 'late callbacks dispatch no paste or characters');
    });
  }
}

test('inactive and invalid numeric paste complete without scheduling input', t => {
  const f = canvasFixture(t, false, false), completed = [];
  assert.equal(browser.mmltkIntegrationPasteNumber(20, 30, result => completed.push(result)), 0);
  browser.mmltkIntegrationDriver(true);
  assert.equal(browser.mmltkIntegrationPasteNumber(NaN, 30, result => completed.push(result)), 0);
  assert.deepEqual(completed, [false, false]);
  assert.deepEqual(f.frames, []);
  assert.deepEqual(f.microtasks, []);
  assert.deepEqual(f.events, []);
});

test('superseded numeric delivery settles the old request and dispatch failure settles the current request', t => {
  const f = canvasFixture(t), old = [], current = [];
  browser.mmltkIntegrationPasteNumber(20, 30, result => old.push(result));
  browser.mmltkIntegrationPasteNumber(20, 30, result => current.push(result));
  assert.deepEqual(old, [false]);
  f.canvas.dispatchEvent = () => { throw new Error('detached canvas'); };
  f.flushMicrotasks();
  f.flushFrames();
  assert.deepEqual(current, [false]);
  browser.mmltkIntegrationCancelNumberEdit();
  assert.deepEqual(current, [false]);
});

// Local draw coordinates deliberately remain below the canvas. The measured
// button and its enclosing frame place this action's pixel probe.
const primaryPaint = {
  light: {start:[53,102,140], stop:[197,15,31], save:[232,235,232], outline:[115,130,141],
    preparing:[255,249,245], warning:[247,99,12], ink:[205,210,217], disabledText:[112,123,131]},
  dark: {start:[56,106,145], stop:[197,15,31], save:[38,49,60], outline:[130,149,166],
    preparing:[74,30,4], warning:[250,160,107], ink:[224,236,248], disabledText:[141,155,168]},
};
function primaryFacts(phase = 0, scale = 1, fill = primaryPaint.light.start, outline = fill,
    ink = primaryPaint.light.ink, foreground = [255,255,255]) {
  const rgb = color => color.map(channel => channel/255);
  return [451, 801, 200, 46, 300, 600, 640, 480, scale, phase, ...rgb(ink), 1, ...rgb(fill), 4, 2, ...rgb(outline), ...rgb(foreground)];
}
function primaryBounds(x = 10, y = 100, height = 46, width = 200) {
  return [x, y, width+2, height+2, x+1, y+1, width, height, 0, 52, 640, 428,
    x+1, y+1, width, Math.max(46,height)];
}
function primaryCapture(f, control, label, active, facts, bounds = primaryBounds(), dark = false) {
  const token = browser.mmltkIntegrationPrimaryAction(control, label, active, dark, facts);
  assert.ok(token > 0);
  const outcomes = [];
  const complete = (outcome, executing) => outcomes.push([outcome, executing]);
  browser.mmltkIntegrationPrimaryActionMeasured(control, token, bounds, complete);
  f.flushFrames();
  assert.equal(outcomes[0]?.[0], 'measure');
  browser.mmltkIntegrationPrimaryActionMeasured(control, token, bounds, complete);
  return {token, outcomes};
}

// Paint a synthetic stroked rounded path at screen coordinates. This fixture
// supplies pixels, independently of the adapter's 400 perimeter sample sites.
function primaryRaster(f, phase, scale, fill, outline, ink, pattern = 'segments', width = 200) {
  const points = [], pixels = new Map(), radius = 3;
  for (const [cx, cy, start] of [[width-4,4,-Math.PI/2], [width-4,42,0], [4,42,Math.PI/2], [4,4,Math.PI]]) {
    for (let index = 0; index <= 64; ++index) {
      const angle = start + index * Math.PI / 128;
      points.push([cx + radius * Math.cos(angle), cy + radius * Math.sin(angle)]);
    }
  }
  const lengths = points.map((point, index) => Math.hypot(point[0]-points[(index+1)%points.length][0], point[1]-points[(index+1)%points.length][1]));
  const perimeter = lengths.reduce((total, length) => total+length, 0);
  // Start at the top-right corner, one straight edge after the top-left tangent.
  let travelled = width-8;
  for (let index = 0; index < points.length; ++index) {
    const [x,y] = points[index], [nextX,nextY] = points[(index+1)%points.length];
    const length = lengths[index], steps = Math.ceil(length * scale * 4);
    for (let step = 0; step < steps; ++step) {
      const fraction = step / steps, distance = travelled + fraction * length;
      const position = ((distance/perimeter-phase)%1+1)%1;
      const blue = pattern === 'solid' || (pattern !== 'idle' && position%0.1 < 0.05 && !(pattern === 'missing' && position < 0.1));
      if (!blue) continue;
      const px = (11+x+(nextX-x)*fraction)*scale, py = (101+y+(nextY-y)*fraction)*scale;
      for (let row=Math.floor(py-1.4*scale); row<=Math.ceil(py+1.4*scale); ++row) {
        for (let column=Math.floor(px-1.4*scale); column<=Math.ceil(px+1.4*scale); ++column) {
          if (Math.hypot(column+0.5-px,row+0.5-py)<=1.4*scale) pixels.set(`${column},${row}`, [...ink,255]);
        }
      }
    }
    travelled += length;
  }
  f.sampling.raster = (x,y) => {
    const segment = pixels.get(`${x},${y}`);
    if (segment) return segment;
    const dx = Math.abs((x+0.5)/scale-11-width/2)-(width/2-4), dy = Math.abs((y+0.5)/scale-124)-19;
    const inset = 4 - Math.hypot(Math.max(0,dx),Math.max(0,dy)) - Math.min(Math.max(dx,dy),0);
    if (pattern === 'bleed' && inset >= 3 && inset <= 5) return [...ink,255];
    const coverage = Math.max(0,Math.min(1,(1-inset)*scale+0.5));
    return [...fill.map((channel,i) => Math.round(channel+coverage*(outline[i]-channel))),255];
  };
}

test('primary action evidence measures the revealed inner frame and bounds all six idle receipts', t => {
  const f = canvasFixture(t, true);
  f.sampling.pixel = () => [53,102,140,255];
  for (const [control,label] of [
    ['train.primary','Start Training'], ['validate.primary','Start Validation'],
    ['predict.primary','Run Predict'], ['export.primary','Run Export'],
    ['live.primary','Start Live'], ['annotation.save','Save Annotations'],
  ]) {
    const {token,outcomes} = primaryCapture(f,control,label,false,primaryFacts());
    assert.equal(outcomes.at(-1)[0], 'observed');
    assert.equal(browser.mmltkIntegrationPrimaryActionCurrent(control,token), true);
    assert.deepEqual(f.sampling.lastRead, [11,101,200,46]);
    for (let index=0;index<64;++index) assert.equal(browser.mmltkIntegrationPrimaryAction(control,label,false,false,primaryFacts()),0);
  }
  assert.equal(browser.mmltkIntegrationPrimaryAction('seventh','unused',false,false,primaryFacts()),0);
  assert.equal(f.allocations.reads,6);
  assert.equal(f.allocations.scratch,1);
  // Each of the six accepted opt-in pixel records gets one report timestamp.
  assert.equal(f.allocations.clock,6);
  assert.deepEqual(f.reports.filter(report => report.event === 'integration.primary_action.pixels').map(report => report.height),[46,46,46,46,46,46]);
});

for (const [mode, paint] of Object.entries(primaryPaint)) {
  for (const [role,label,scale] of [['stop','Stop Export',1], ['save','Save Annotations',2], ['preparing','Stop Live',1.5]]) {
    test(`${label} ${role} retains its ${mode} core and moving segments at scale ${scale}`, t => {
      const f = canvasFixture(t,true), dark = mode === 'dark';
      f.canvas.width *= scale; f.canvas.height *= scale;
      const control = role === 'save' ? 'annotation.save' : role === 'stop' ? 'export.primary' : 'live.primary';
      const fill = paint[role], outline = role === 'save' ? paint.outline : role === 'preparing' ? paint.warning : fill;
      const facts = phase => primaryFacts(phase,scale,fill,outline,paint.ink,role === 'save' ? paint.disabledText : [255,255,255]);
      for (const phase of [0,0.05]) {
        primaryRaster(f,phase,scale,fill,outline,paint.ink);
        const {token,outcomes} = primaryCapture(f,control,label,true,facts(phase),primaryBounds(),dark);
        assert.equal(outcomes.at(-1)[0],phase === 0 ? 'retry' : 'observed');
        if (phase === 0) assert.equal(browser.mmltkIntegrationPrimaryAction(control,label,true,dark,facts(0.1)),0);
        else assert.equal(browser.mmltkIntegrationPrimaryActionCurrent(control,token),true);
      }
      assert.equal(browser.mmltkIntegrationPrimaryAction(control,label,true,dark,facts(0.09)),0);
      assert.equal(f.allocations.reads,2);
      const reports = f.reports.filter(report => report.event === 'integration.primary_action.pixels');
      assert.deepEqual(reports.map(report => report.phase),[0,0.05]);
      for (const report of reports) {
        assert.deepEqual(report.core,fill);
        assert.equal(report.label,label);
        assert.equal(report.dark,dark);
        assert.equal(report.segments,10);
        assert.equal(report.band_leaks,0);
      }
    });
  }
}

test('primary measurements reject clipping and changed final geometry then retry after reveal', t => {
  const f = canvasFixture(t,true);
  f.sampling.pixel = () => [53,102,140,255];
  let facts = primaryFacts();
  const mismatched = [[4,12],[5,103],[6,199],[7,45],[8,11],[9,101]].map(([index,value]) => {
    const bounds = primaryBounds();
    bounds[index] = value;
    return bounds;
  });
  for (const bounds of [primaryBounds(10,470),primaryBounds(10,700),primaryBounds(-100,100),...mismatched]) {
    const token = browser.mmltkIntegrationPrimaryAction('train.primary','Start Training',false,false,facts);
    let outcome;
    browser.mmltkIntegrationPrimaryActionMeasured('train.primary',token,bounds,value => { outcome=value; });
    assert.equal(outcome,'invalidated');
  }
  const token = browser.mmltkIntegrationPrimaryAction('train.primary','Start Training',false,false,facts);
  browser.mmltkIntegrationPrimaryActionMeasured('train.primary',token,primaryBounds(),()=>{});
  f.flushFrames();
  browser.mmltkIntegrationPrimaryActionMeasured('train.primary',token,primaryBounds(20,110),outcome => assert.equal(outcome,'invalidated'));
  assert.equal(f.allocations.reads,0);
  facts = primaryFacts(); facts[4] += 20; facts[5] += 30;
  const result = primaryCapture(f,'train.primary','Start Training',false,facts,primaryBounds(20,110));
  assert.equal(result.outcomes.at(-1)[0],'observed');
  assert.deepEqual(f.sampling.lastRead,[21,111,200,46]);
  facts[3] = 74;
  const wrapped = primaryCapture(f,'train.primary','Start Training',false,facts,primaryBounds(20,110,74));
  assert.equal(wrapped.outcomes.at(-1)[0],'observed');
  assert.deepEqual(f.sampling.lastRead,[21,111,200,74]);
  // The fixture label requires 46 pixels. Reject a shorter control even
  // if the measured button and its drawn bounds agree.
  facts[3] = 45;
  const clipped = browser.mmltkIntegrationPrimaryAction('train.primary','Start Training',false,false,facts);
  assert.ok(clipped>0);
  browser.mmltkIntegrationPrimaryActionMeasured('train.primary',clipped,primaryBounds(20,110,45),
    outcome => assert.equal(outcome,'invalidated'));
  facts[3] = 0;
  assert.equal(browser.mmltkIntegrationPrimaryAction('train.primary','Start Training',false,false,facts),0);
});

for (const [mode,hover,pressed] of [['light',[43,88,124],[35,74,105]], ['dark',[66,123,165],[48,92,127]]]) {
  test(`primary pixels follow the held and released ${mode} button`, t => {
    const f = canvasFixture(t,true), dark = mode === 'dark', control = 'train.primary', label = 'Start Training';
    for (const fill of [hover,pressed,hover]) {
      f.sampling.pixel = () => [...fill,255];
      const {token,outcomes} = primaryCapture(f,control,label,false,
        primaryFacts(0,1,fill,fill,primaryPaint[mode].ink),primaryBounds(),dark);
      assert.equal(outcomes.at(-1)[0],'observed');
      assert.equal(browser.mmltkIntegrationPrimaryActionCurrent(control,token),true);
    }
    assert.deepEqual(f.reports.filter(report => report.event === 'integration.primary_action.pixels').map(report => report.core),
      [hover,pressed,hover]);
  });
}

test('primary capture rejects stale callbacks after scroll, navigation, layout, resize and scale changes', t => {
  const f = canvasFixture(t,true);
  f.sampling.pixel = () => [53,102,140,255];
  for (const invalidate of [
    () => f.input('wheel'),
    () => browser.mmltkIntegrationPrimaryPage('navigation.explore',1),
    () => { const facts=primaryFacts(); facts[1]+=10; browser.mmltkIntegrationPrimaryAction('train.primary','Start Training',false,false,facts); },
    () => { f.canvas.width+=10; },
    () => { f.css.width+=10; },
    () => browser.mmltkIntegrationPrimaryPage('navigation.train',1.5),
    () => { const facts=primaryFacts(0,2); browser.mmltkIntegrationPrimaryAction('train.primary','Start Training',false,false,facts); },
    () => browser.mmltkIntegrationResetScenario(),
    () => browser.mmltkIntegrationInitialize(false),
  ]) {
    browser.mmltkIntegrationResetScenario();
    browser.mmltkIntegrationInitialize(true);
    const token=browser.mmltkIntegrationPrimaryAction('train.primary','Start Training',false,false,primaryFacts());
    const outcomes=[];
    browser.mmltkIntegrationPrimaryActionMeasured('train.primary',token,primaryBounds(),outcome=>outcomes.push(outcome));
    invalidate();
    f.flushFrames();
    assert.deepEqual(outcomes,['invalidated']);
    assert.equal(browser.mmltkIntegrationPrimaryActionCurrent('train.primary',token),false);
  }
  assert.equal(f.allocations.reads,0);
});

test('primary observations scale measured logical coordinates exactly once and reject stale receipts', t => {
  const f=canvasFixture(t,true);
  f.canvas.width=1280; f.canvas.height=960;
  f.sampling.pixel=()=>[53,102,140,255];
  const {token,outcomes}=primaryCapture(f,'train.primary','Start Training',false,primaryFacts(0,2));
  assert.equal(outcomes.at(-1)[0],'observed');
  assert.deepEqual(f.sampling.lastRead,[22,202,400,92]);
  f.input('wheel');
  assert.equal(browser.mmltkIntegrationPrimaryActionCurrent('train.primary',token),false);
  const result=primaryCapture(f,'train.primary','Start Training',false,primaryFacts(0,2));
  assert.equal(result.outcomes.at(-1)[0],'observed');
  assert.equal(browser.mmltkIntegrationPrimaryActionCurrent('train.primary',result.token),true);
});

for (const [dpi, uiScale] of [[1,1.5], [1.25,1.5], [2,1.5]]) {
  test(`primary capture uses applied UI scale ${uiScale} and backing scale ${dpi} despite a stale renderer hint`, t => {
    const f=canvasFixture(t,true);
    f.canvas.width=640*dpi; f.canvas.height=480*dpi;
    f.sampling.pixel=()=>[53,102,140,255];
    browser.mmltkIntegrationPrimaryPage('navigation.train',uiScale);
    const {outcomes}=primaryCapture(f,'train.primary','Start Training',false,primaryFacts(0,1));
    assert.equal(outcomes.at(-1)[0],'observed');
    const scale=dpi*uiScale, left=Math.floor(11*scale), top=Math.floor(101*scale);
    assert.deepEqual(f.sampling.lastRead,[left,top,Math.ceil(211*scale)-left,Math.ceil(147*scale)-top]);
  });
}

test('primary mismatches have bounded retries and quiet reporting has no observation work', t => {
  const f=canvasFixture(t,true);
  for (let attempt=0;attempt<32;++attempt) {
    const {outcomes}=primaryCapture(f,'train.primary','Start Training',false,primaryFacts());
    assert.equal(outcomes.at(-1)[0],'retry');
  }
  assert.equal(browser.mmltkIntegrationPrimaryAction('train.primary','Start Training',false,false,primaryFacts()),0);
  assert.equal(f.allocations.reads,32);
  browser.mmltkIntegrationInitialize(false);
  const before={...f.allocations};
  for (let index=0;index<64;++index) {
    assert.equal(browser.mmltkIntegrationPrimaryAction('train.primary','Start Training',false,false,primaryFacts()),0);
    browser.mmltkIntegrationPrimaryPage('navigation.train',1);
    assert.equal(browser.mmltkIntegrationPrimaryActionCurrent('train.primary',1),false);
  }
  assert.deepEqual(f.allocations,before);
  assert.deepEqual(f.frames,[]);
});

for (const [mode, paint] of Object.entries(primaryPaint)) {
  test(`disabled idle action accepts ordinary ${mode} fill and outline and rejects a solid ring`, t => {
    const f = canvasFixture(t,true), dark = mode === 'dark';
    const facts = primaryFacts(0,1,paint.save,paint.outline,paint.ink,paint.disabledText);
    for (const pattern of ['solid','idle']) {
      primaryRaster(f,0,1,paint.save,paint.outline,paint.ink,pattern);
      const result = primaryCapture(f,'annotation.save','Save Annotations',false,facts,primaryBounds(),dark);
      assert.equal(result.outcomes.at(-1)[0],pattern === 'solid' ? 'retry' : 'observed');
    }
  });
}

test('active Stop rejects a wrong core, solid or missing segments, and paint inside the band', t => {
  const f = canvasFixture(t,true), {stop,start,ink} = primaryPaint.light;
  for (const [pattern,fill] of [['segments',start], ['solid',stop], ['idle',stop], ['missing',stop], ['bleed',stop]]) {
    primaryRaster(f,0,1,fill,fill,ink,pattern);
    const result = primaryCapture(f,'export.primary','Stop Export',true,primaryFacts(0,1,stop,stop,ink));
    assert.equal(result.outcomes.at(-1)[0],'retry');
  }
  assert.equal(f.reports.some(report => report.event === 'integration.primary_action.pixels'),false);
});

test('second active receipt requires displaced pixels when two reported phases admit the same raster', t => {
  const f = canvasFixture(t,true), {stop,ink} = primaryPaint.light, scale = 2, width = 150;
  f.canvas.width *= scale; f.canvas.height *= scale;
  const capture = (phase,control = 'export.primary',label = 'Stop Export') => {
    const facts = primaryFacts(phase,scale,stop,stop,ink);
    facts[2] = width;
    return primaryCapture(f,control,label,true,facts,primaryBounds(10,100,46,width));
  };
  const paint = phase => primaryRaster(f,phase,scale,stop,stop,ink,'segments',width);
  const accepted = control => f.reports.filter(report => report.control === control &&
    report.event === 'integration.primary_action.pixels').map(report => report.phase);

  // Each reported phase individually fits these same sampled dash endpoints.
  paint(0.00925);
  capture(0.1185,'validate.primary','Stop Validation');
  assert.deepEqual(accepted('validate.primary'),[0.1185]);
  capture(0);
  assert.deepEqual(accepted('export.primary'),[0]);

  const frozen = capture(0.1185);
  assert.equal(frozen.outcomes.at(-1)[0],'retry');
  assert.equal(browser.mmltkIntegrationPrimaryActionCurrent('export.primary',frozen.token),false);
  paint(0.0099); // Less than one backing pixel of endpoint variation.
  assert.equal(capture(0.1185).outcomes.at(-1)[0],'retry');
  assert.deepEqual(accepted('export.primary'),[0]);

  paint(0.05);
  const advanced = capture(0.05);
  assert.equal(advanced.outcomes.at(-1)[0],'observed');
  assert.equal(browser.mmltkIntegrationPrimaryActionCurrent('export.primary',advanced.token),true);
  assert.deepEqual(accepted('export.primary'),[0,0.05]);
});

test('benchmark color evidence samples both the measured marker and its caption before input', t => {
  const f = canvasFixture(t, true);
  const ink = [48, 118, 90, 255], base = [248, 248, 248, 255], ordinary = [30, 30, 30, 255];
  for (const missing of ['', 'marker', 'label']) {
    const colors = Float64Array.from([...ink, ...ordinary, ...ink, ...base], channel => channel / 255);
    const region = Float64Array.of(18, 10, 16, 16, 42, 10, 80, 20);
    f.sampling.raster = (x, y) => {
      if (y === 10) return (x < 34 ? missing === 'marker' : missing === 'label') ? ordinary : ink;
      if (x >= 34 && x < 42) return ink;
      return base;
    };
    browser.mmltkIntegrationRenderedStyle('train.dataset.benchmark_override', 'benchmark-accent',
      ...colors.slice(0, 4), 130, 36, colors, region);
    colors.fill(0);
    region.fill(0);
    f.sampling.raster = () => base;
    f.flushFrames();
    const report = f.reports.findLast(row => row.event === 'integration.rendered_style');
    assert.equal(report.marker_ink, missing === 'marker' ? 0 : 16);
    assert.equal(report.label_ink, missing === 'label' ? 0 : 80);
    assert.equal(report.checkbox[0], ink[0] / 255);
  }
  assert.equal(f.allocations.copies, 3);
});

test('workflow chart proof samples strokes and dots inside the measured data area with clear background', t => {
  const f = canvasFixture(t, true);
  for (const curveY of [1, 78, null, 'wrong-location', 'wrong-color', 'wrong-surface', 'solid', 'old-layout', 'clipped', 'resized']) {
    const outcomes = [];
    const ink = curveY === 78 ? [30, 30, 30] : [20, 180, 40], background = [128, 128, 128];
    const marker = typeof curveY === 'number' ? curveY : 1;
    const curve = Float64Array.of(curveY === 'old-layout' ? 45 : 75, 80, 2, ...background.map(c => c / 255), 40, marker, 1, ...ink.map(c => c / 255));
    f.sampling.raster = (x, y) => {
      if (x < 25 || curveY === 'solid') return [...ink, 255];
      const line = curveY === 'wrong-location' ? 30 : marker;
      if (curveY === null || y < line || y >= line + 2) return curveY === 'wrong-surface' ? [0, 0, 0, 255] : [...background, 255];
      return curveY === 'wrong-color' ? [180, 20, 40, 255] : [...ink, 255];
    };
    browser.mmltkIntegrationWorkflowPixels('plot.area.1', [23, curveY === 'clipped' ? -3 : -2, 79, 84], true, [],
      0, 0, -1, 0, [], (...values) => outcomes.push(values), [], [], false, curve);
    curve.fill(0);
    if (curveY === 'resized') f.css.width /= 2;
    f.flushFrames();
    assert.deepEqual(outcomes.at(-1), ['old-layout', 'resized', 'clipped'].includes(curveY) ? ['invalidated', 0, 0] :
      ['observed', 75 * 80, typeof curveY === 'number' ? 150 : 0]);
  }
  // A double-density backing store and 90% UI scaling are independent.
  f.css.height /= 2;
  for (const shifted of [true, false]) {
    const outcomes = [];
    const ink = [168, 160, 255], fill = [32, 33, 38];
    const curve = Float64Array.of(90, 72, 1.8, ...fill.map(c => c / 255),
      45, 36, 3.3 * .9, ...ink.map(c => c / 255));
    f.sampling.raster = (x, y) => [
      ...(Math.hypot(x - (shifted ? 52 : 110), y - 92) < 5.94 ? ink : fill), 255,
    ];
    browser.mmltkIntegrationWorkflowPixels('plot.area.1', [8.2, 8.2, 93.6, 75.6], true, [],
      0, 0, -1, 0, [], (...values) => outcomes.push(values), [], [], false, curve);
    f.flushFrames();
    const [status, sampled, visible] = outcomes.at(-1);
    assert.equal(status, 'observed');
    assert.equal(sampled, 180 * 144);
    if (shifted) assert.equal(visible, 0);
    else assert.ok(visible > 95 && visible < 120);
  }
});

test('workflow progress pixels match the current count, theme ink and measured rectangle', t => {
  const fixture = canvasFixture(t, true);
  const ink = [20, 100, 180], track = [50, 50, 50];
  fixture.sampling.raster = (x, y) => [...(y < 30 ? (x < 25 ? ink : track) : [255, 255, 255]), 255];
  const capture = (fraction, top = 0, color = ink) => {
    const outcomes = [];
    browser.mmltkIntegrationWorkflowPixels('train.progress.bar', [0, top, 100, 30], false,
      [fraction, ...[...color, ...track].map(value => value / 255)], 0, 0, -1, 0, [],
      (...result) => outcomes.push(result), [], [], false);
    fixture.flushFrames();
    return outcomes.at(-1);
  };
  assert.deepEqual(capture(0.25), ['observed', 100, 25]);
  for (const stale of [capture(0.75), capture(0.25, 40), capture(0.25, 0, [180, 100, 20])]) {
    assert.deepEqual(stale, ['invalidated', 0, 0]);
  }
});

test('workflow gallery proof requires a ready tile, exact receipt and image pixels', t => {
  const f = canvasFixture(t, true);
  const control = 'explore.gallery.workspace';
  const capture = (raster, tile = [0, 20, 20, 40, 40], stale = false) => {
    const outcomes = [];
    f.sampling.raster = raster;
    browser.mmltkIntegrationReceipt(control, 'gallery-proof', largeSource, largePresentation);
    browser.mmltkIntegrationWorkflowPixels(control, [0, 0, 100, 80], false, [],
      largeSource, largePresentation, -1, 0, [], (...values) => outcomes.push(values), tile, [], false);
    if (stale) browser.mmltkIntegrationReceipt(control, 'replaced-gallery', largeSource, largePresentation + 1n);
    f.flushFrames();
    return outcomes.at(-1)[0];
  };
  assert.equal(capture(() => [48, 80, 112, 255]), 'observed');
  assert.equal(capture(() => [64, 64, 64, 255]), 'failed');
  assert.equal(capture(() => [48, 80, 112, 255], []), 'failed');
  assert.equal(capture(() => [48, 80, 112, 255], [0, 20, 20, 40, 40], true), 'invalidated');
  const proof = f.reports.find(record => record.event === 'integration.workflow.pixels' && record.matched);
  assert.equal(proof.a, String(largeSource));
  assert.equal(proof.b, String(largePresentation));
  assert.equal(proof.compiled_index, 0);
  assert.equal(proof.ready_tile, true);
  assert.ok(proof.sample_width <= 8 && proof.sample_height <= 8);
});

test('restored validation cells reject black and tinted atlas placeholders', t => {
  const f = canvasFixture(t, true);
  for (const [rgb, expected] of [
    [[48, 80, 112, 255], 'observed'],
    [[0, 0, 0, 255], 'failed'],
    [[24, 18, 35, 255], 'failed'],
  ]) {
    const outcomes = [];
    f.sampling.raster = () => rgb;
    browser.mmltkIntegrationReceipt('validate.samples.atlas', 'restored', 7, 11);
    browser.mmltkIntegrationWorkflowPixels('validate.samples.atlas', [0, 0, 100, 80], false, [],
      7, 11, -1, 0, [], (...values) => outcomes.push(values), [], [], true);
    f.flushFrames();
    assert.equal(outcomes.at(-1)[0], expected);
  }
});

const validationWorkspace = 'validate.detail.image';
const captionPatch = [20, 20, 24, 12, 0, 255, 255, 255, 0, 0];
function captionRaster(stage, broken = false) {
  return (x, y) => {
    if (x < 20 || x >= 44 || y < 20 || y >= 32) return [48, 80, 112, 255];
    const mode = stage % 4;
    if (mode === 2) return [48, 80, 112, 255];
    const gtGlyph = x >= 24 && x < 28 && y >= 23 && y < 29;
    if (mode === 3 || (broken && mode === 0 && gtGlyph)) {
      return gtGlyph ? [0, 0, 0, 255] : [0, 255, 255, 255];
    }
    return x >= 34 && x < 37 && y >= 23 && y < 29 ? [255, 255, 255, 255] : [255, 0, 0, 255];
  };
}
function workflowCaption(fixture, stage, results, patches = captionPatch, caseIndex = 6) {
  browser.mmltkIntegrationReceipt(validationWorkspace, `caption-geometry-${stage}`, 7 + stage, 11 + stage);
  browser.mmltkIntegrationWorkflowPixels(validationWorkspace, [0, 0, 100, 80], false, [],
    7 + stage, 11 + stage, stage, caseIndex, patches, (...values) => results.push(values), [], [], false);
  fixture.flushFrames();
}

test('workflow caption patches compare completed layers including GT glyphs under Det backgrounds', t => {
  const f = canvasFixture(t, true), results = [];
  for (let stage = 0; stage <= 8; ++stage) {
    f.sampling.raster = captionRaster(stage);
    workflowCaption(f, stage, results);
    assert.equal(results.at(-1)[0], 'observed');
  }
  const evidence = f.reports.filter(record => record.event === 'integration.workflow.caption_pixels');
  assert.equal(evidence.length, 9);
  assert.ok(evidence[3].glyphs > 0);
  assert.equal(evidence[4].compared, 24 * 12);
  assert.equal(evidence[8].verified, 1);
  assert.equal(f.allocations.copies, 9, 'caption and ordinary workflow pixels share one canvas snapshot');
  assert.equal(f.reports.some(record => record.event === 'integration.annotation_swatch'), false);
});

test('workflow caption oracle rejects GT glyphs surviving the Det background', t => {
  const f = canvasFixture(t, true), results = [];
  for (let stage = 0; stage <= 4; ++stage) {
    f.sampling.raster = captionRaster(stage, stage === 4);
    workflowCaption(f, stage, results);
  }
  assert.equal(results.at(-1)[0], 'failed');
  assert.ok(f.reports.some(record => record.detail?.includes('completely cover ground-truth')));
});

test('workflow caption probes keep invalidation and disabled execution independent of evidence', t => {
  const f = canvasFixture(t, true), results = [];
  browser.mmltkIntegrationReceipt(validationWorkspace, 'before', 7, 11);
  browser.mmltkIntegrationWorkflowPixels(validationWorkspace, [0, 0, 100, 80], false, [],
    7, 11, 1, 6, captionPatch, (...values) => results.push(values), [], [], false);
  browser.mmltkIntegrationReceipt(validationWorkspace, 'after', 8, 12);
  f.flushFrames();
  assert.deepEqual(results, [['invalidated', 0, 0]]);
  assert.equal(f.allocations.reads, 0);
  browser.mmltkIntegrationInitialize(false);
  browser.mmltkIntegrationWorkflowPixels(validationWorkspace, [0, 0, 100, 80], false, [],
    8, 12, 1, 6, { [Symbol.iterator]() { throw new Error('disabled caption collection'); } },
    (...values) => results.push(values), [], [], false);
  assert.equal(f.allocations.reads, 0);
  assert.equal(f.frames.length, 0);
});

test('workflow caption probes reject malformed bounds, absent RGB, and missing overlap proof', t => {
  const f = canvasFixture(t, true), results = [];
  for (const patches of [captionPatch.slice(1), [...captionPatch, ...new Array(80).fill(0)],
    [20, 20, 513, 12, 0, 255, 255, 255, 0, 0],
    [20, 20, 24, 12, 0, 256, 255, 255, 0, 0],
    [-10, 20, 24, 12, 0, 255, 255, 255, 0, 0]]) {
    workflowCaption(f, 1, results, patches);
    assert.equal(results.at(-1)[0], 'failed');
  }
  f.sampling.pixel = () => [64, 64, 64, 255];
  workflowCaption(f, 1, results);
  assert.equal(results.at(-1)[0], 'failed', 'explicit RGB must be observed');
  workflowCaption(f, 8, results, []);
  assert.equal(results.at(-1)[0], 'failed', 'a compiled oracle without overlap is not acceptance');
});


test('workflow caption baselines cannot prove a replacement geometry or survive canvas failure', t => {
  const f = canvasFixture(t, true), results = [];
  for (let stage = 1; stage <= 3; ++stage) {
    f.sampling.raster = captionRaster(stage);
    workflowCaption(f, stage, results);
  }
  f.sampling.raster = captionRaster(8);
  workflowCaption(f, 8, results, [21, ...captionPatch.slice(1)]);
  assert.equal(results.at(-1)[0], 'failed', 'new geometry cannot inherit a layer comparison');
  f.sampling.error = new Error('canvas unavailable');
  const before = results.length;
  workflowCaption(f, 1, results);
  assert.deepEqual(results.at(-1), ['failed', 0, 0]);
  browser.mmltkIntegrationResetScenario();
  f.flushFrames();
  assert.equal(results.length, before + 1, 'failure completes its exact request once');
});


test('workflow captions sample explicit backing pixels without a second CSS scale', t => {
  const f = canvasFixture(t, true), results = [];
  f.css.width = 320;
  f.css.height = 240;
  const reads = [];
  f.sampling.raster = (x, y) => { reads.push([x, y]); return captionRaster(1)(x, y); };
  workflowCaption(f, 1, results);
  assert.equal(results.at(-1)[0], 'observed');
  assert.deepEqual(reads[0], [20, 20]);
  assert.deepEqual(reads[24 * 12 - 1], [43, 31]);
  assert.deepEqual(reads[24 * 12], [30, 20], 'ordinary workflow bounds still use CSS conversion');
  assert.equal(f.allocations.copies, 1);
});

test('workflow overlap proof cannot borrow Det background from another patch', t => {
  const f = canvasFixture(t, true), results = [];
  const patches = [...captionPatch, 60, ...captionPatch.slice(1)];
  for (let stage = 1; stage <= 4; ++stage) {
    f.sampling.raster = (x, y) => {
      if (x >= 20 && x < 44 && y >= 20 && y < 32) {
        // A has the Det background and a GT background, but no GT glyph.
        return stage === 2 ? [48, 80, 112, 255] :
          (stage === 3 ? [0, 255, 255, 255] : [255, 0, 0, 255]);
      }
      if (x >= 60 && x < 84 && y >= 20 && y < 32) {
        // B has GT glyphs, but neither Det-only nor combined contains Det.
        return stage === 3 ? captionRaster(3)(x - 40, y) : [48, 80, 112, 255];
      }
      return [48, 80, 112, 255];
    };
    workflowCaption(f, stage, results, patches);
    if (results.at(-1)[0] === 'failed') break;
  }
  assert.equal(results.at(-1)[0], 'failed');
  assert.ok(f.reports.some(record => record.detail?.includes('expected colors')));
});

for (const leak of ['gt-background', 'det-background', 'gt-glyph', 'det-glyph']) {
  test(`workflow hidden state rejects partial ${leak} leakage in its own patch`, t => {
    const f = canvasFixture(t, true), results = [];
    for (let stage = 1; stage <= 3; ++stage) {
      f.sampling.raster = (x, y) => {
        if (stage === 2) {
          if (leak === 'gt-background' && x === 22 && y === 22) return [0, 255, 255, 255];
          if (leak === 'det-background' && x === 22 && y === 22) return [255, 0, 0, 255];
          if (leak === 'gt-glyph' && x === 24 && y === 23) return [0, 0, 0, 255];
          if (leak === 'det-glyph' && x === 34 && y === 23) return [255, 255, 255, 255];
        }
        return captionRaster(stage)(x, y);
      };
      workflowCaption(f, stage, results);
      if (results.at(-1)[0] === 'failed') break;
    }
    assert.equal(results.at(-1)[0], 'failed');
    assert.ok(f.reports.some(record => record.detail?.includes('hidden validation captions retained')));
  });
}

for (const stage of [1, 3]) {
  test(`workflow single layer ${stage} rejects the other layer's partial caption`, t => {
    const f = canvasFixture(t, true), results = [];
    f.sampling.raster = (x, y) => x === 22 && y === 22 ?
      (stage === 1 ? [0, 255, 255, 255] : [255, 0, 0, 255]) : captionRaster(stage)(x, y);
    workflowCaption(f, stage, results);
    assert.equal(results.at(-1)[0], 'failed');
  });
}


const datasetDividers = [10, 220, 200, 9, 10, 240, 200, 13];
const datasetBars = [10, 30, 200, 4, 10, 65, 200, 6, 10, 100, 200, 4];
const datasetPaint = [0.5, 0.5, 0.5, 1, 1, 1, 1, 0.2, 0.2, 0.2, 0.8, 0.8, 0.8];
function datasetRaster(x, y) {
  if (y >= 220) return (y === 224 || y === 246) && x >= 10 && x < 210 ? [128,128,128,255] : [255,255,255,255];
  if (y === 32) return [255,255,255,255];
  if (y === 68 || y === 102) return x < 57 ? [51,51,51,255] : [204,204,204,255];
  return x % 8 < 4 ? [32, 32, 32, 255] : [240, 240, 240, 255];
}

for (const empty of [false, true]) {
test(`Dataset component probes validate rendered content and collapsed failure layout: empty=${empty}`, t => {
  const f = canvasFixture(t, true);
  f.sampling.raster = datasetRaster;
  const result = [];
  browser.mmltkIntegrationDatasetPixels(empty ? 206 : 200, [10, 10, 224, empty ? 0 : 200], datasetDividers, empty ? [] : datasetBars, datasetPaint, 1, "", [], value => result.push(value));
  assert.deepEqual(result, []);
  f.frames.shift()();
  assert.deepEqual(result, []);
  f.flushFrames();
  assert.deepEqual(result, ['observed']);
  assert.equal(f.allocations.copies, 1);
  const pixels = f.reports.find(record => record.event === 'integration.dataset_pixels');
  assert.equal(pixels.a, empty ? '206' : '200');
  assert.equal(pixels.detail, empty ? 'empty-component' : 'component-canvas');
  assert.equal(f.allocations.reads, empty ? 2 : 3);
  assert.equal(f.reports.filter(record => record.event === 'integration.dataset_divider_pixels').length, 2);
});
}

test('Dataset component probes reject blank output and cancelled ownership', t => {
  const f = canvasFixture(t, true);
  const result = [];
  browser.mmltkIntegrationDatasetPixels(200, [10, 10, 224, 200], datasetDividers, datasetBars, datasetPaint, 1, "", [], value => result.push(value));
  f.flushFrames(); f.flushFrames();
  assert.deepEqual(result, ['failed']);
  browser.mmltkIntegrationDatasetPixels(206, [10, 10, 224, 20], datasetDividers, [], datasetPaint, 1, "", [], value => result.push(value));
  f.flushFrames();
  assert.deepEqual(result, ['failed', 'failed']);
  browser.mmltkIntegrationDatasetPixels(201, [10, 10, 224, 200], datasetDividers, datasetBars, datasetPaint, 1, "", [], value => result.push(value));
  browser.mmltkIntegrationInitialize(false);
  f.flushFrames(); f.flushFrames();
  assert.deepEqual(result, ['failed', 'failed', 'invalidated']);
});


for (const defect of ['missing-fill', 'wrong-ratio', 'stale-acquisition', 'shifted-rule']) {
  test(`Dataset rejects ${defect} in an otherwise valid rendering`, t => {
    const f = canvasFixture(t, true), result = [];
    f.sampling.raster = (x,y) => {
      if (defect === 'shifted-rule' && (y === 244 || y === 246)) return datasetRaster(x, 490 - y);
      if (defect === 'stale-acquisition' && y === 32) return datasetRaster(x, 102);
      if (defect === 'wrong-ratio' && y === 68) return datasetRaster(x + 10, y);
      if (defect === 'missing-fill' && y === 102) return [204,204,204,255];
      return datasetRaster(x,y);
    };
    browser.mmltkIntegrationDatasetPixels(200, [10, 10, 224, 200], datasetDividers, datasetBars, datasetPaint, 1, '', [], value => result.push(value));
    f.flushFrames();
    assert.deepEqual(result, ['failed']);
  });
}

test('Dataset drag uses real held pointer movement and retires its release', t => {
  const f = canvasFixture(t, true);
  const delivered = [];
  browser.mmltkIntegrationDatasetInput(0, [20, 40, 160, 24], '', value => delivered.push(value));
  f.flushMicrotasks();
  assert.deepEqual(f.events, ['pointermove', 'pointerdown']);
  assert.deepEqual(delivered, []);
  f.flushFrames();
  assert.equal(f.events.filter(event => event === 'pointermove').length, 5);
  assert.equal(f.events.at(-1), 'pointerup');
  assert.deepEqual(delivered, [true]);
});


test('Dataset held input releases only after the real wheel stage', t => {
  const f = canvasFixture(t, true);
  const result = [];
  for (const action of [2, 4, 3]) {
    browser.mmltkIntegrationDatasetInput(action, [20, 40, 160, 24], '10000', value => result.push(value));
    f.flushMicrotasks(); f.flushFrames();
  }
  assert.deepEqual(f.events, ['pointerdown', 'wheel', 'pointerup']);
  assert.deepEqual(result, [true, true, true]);
});

for (const blank of [false, true]) {
  test(`Dataset drawn label pixels reject blank=${blank}`, t => {
    const f = canvasFixture(t, true), result = [];
    if (!blank) f.sampling.raster = (x, y) => x % 8 < 4 ? [32, 32, 32, 255] : [240, 240, 240, 255];
    browser.mmltkIntegrationDatasetPixels(5, [], [], [], [], 1, 'train.dataset.validation.coconut.description', [10, 10, 200, 16, 16], value => result.push(value));
    f.flushFrames(); f.flushFrames();
    assert.deepEqual(result, [blank ? 'failed' : 'observed']);
    assert.equal(f.allocations.copies, 1);
    assert.equal(f.reports.find(record => record.event === 'integration.dataset_label_pixels').d, blank ? '0' : '1');
  });
}

for (const labels of [false, true]) {
  test(`Dataset owns borrowed Wasm facts across reuse and growth: labels=${labels}`, t => {
    const f = canvasFixture(t, true), results = [];
    f.sampling.raster = datasetRaster;
    const memory = new WebAssembly.Memory({initial: 1});
    const borrowed = new Float64Array(memory.buffer, 0, 42);
    borrowed.set([10, 10, 224, 200, ...datasetDividers, ...datasetBars, ...datasetPaint, 10, 10, 200, 16, 16]);
    browser.mmltkIntegrationDatasetPixels(labels ? 5 : 200, borrowed.subarray(0, 4),
      borrowed.subarray(4, 12), borrowed.subarray(12, 24), borrowed.subarray(24, 37), 1,
      labels ? 'train.dataset.validation.coconut.description' : '',
      borrowed.subarray(37, labels ? 42 : 37), (...values) => results.push(values));
    borrowed.fill(-1000);
    memory.grow(1);
    f.flushFrames();
    assert.deepEqual(results, [['observed', 0, 0]]);
    assert.equal(f.allocations.copies, 1);
    assert.equal(f.allocations.reads, 3);
    f.flushFrames();
    assert.equal(results.length, 1);
  });
}

for (const retire of ['disable', 'replace', 'reset', 'resize', 'css']) {
  test(`Dataset retired capture is inert and a fresh request works: ${retire}`, t => {
    const f = canvasFixture(t, true), results = [];
    f.sampling.raster = x => x % 8 < 4 ? [32, 32, 32, 255] : [240, 240, 240, 255];
    const admit = () => browser.mmltkIntegrationDatasetPixels(5, [], [], [], [], 1,
      'train.dataset.validation.coconut.description', [10, 10, 200, 16, 16],
      (...values) => results.push(values));
    admit();
    f.frames.shift()();
    if (retire === 'disable' || retire === 'replace') browser.mmltkIntegrationInitialize(false);
    if (retire === 'replace') browser.mmltkIntegrationInitialize(true);
    if (retire === 'reset') browser.mmltkIntegrationResetScenario();
    if (retire === 'resize') ++f.canvas.width;
    if (retire === 'css') ++f.css.width;
    f.flushFrames();
    assert.deepEqual(results, [['invalidated', 0, 0]]);
    assert.equal(f.allocations.copies, 0);
    assert.equal(f.allocations.reads, 0);
    assert.equal(f.allocations.scratch, 0);
    assert.deepEqual(f.reports, []);
    browser.mmltkIntegrationInitialize(true);
    admit();
    f.flushFrames();
    assert.deepEqual(results, [['invalidated', 0, 0], ['observed', 0, 0]]);
    assert.equal(f.allocations.copies, 1);
  });
}


test('Dataset same-key supersession and reporting retirement have scoped zero-work receipts', t => {
  const f = canvasFixture(t, true), results = [];
  f.sampling.raster = datasetRaster;
  const admit = step => browser.mmltkIntegrationDatasetPixels(200,
    [10, 10, 224, 200], datasetDividers, datasetBars, datasetPaint, 1, '', [],
    outcome => results.push([step, outcome]), 100 + step, step);
  admit(2);
  admit(3);
  f.flushFrames();
  admit(5);
  browser.mmltkIntegrationDatasetCustody(5);
  const before = {...f.allocations}, reportCount = f.reports.length;
  f.flushFrames();
  // Deferred and drained custody receipts each retain a diagnostic timestamp.
  assert.deepEqual(f.allocations, {...before, clock: before.clock + 2});
  assert.deepEqual(f.reports.slice(reportCount).map(record => record.detail), ['deferred', 'drained']);
  const retirement = f.reports.find(record => record.case === 5 && record.detail === 'drained');
  assert.notEqual(retirement.owner, retirement.current_owner);
  assert.equal(retirement.scratch_empty, true);
  assert.equal(retirement.owner_reports, 0);
  admit(6);
  f.flushFrames();
  assert.deepEqual(results, [[2, 'invalidated'], [3, 'observed'], [5, 'invalidated'], [6, 'observed']]);
  const receipts = f.reports.filter(record => record.event === 'integration.dataset_custody');
  for (const step of [2, 5]) {
    const terminal = receipts.filter(record => record.case === step && record.detail === 'invalidated');
    assert.equal(terminal.length, 1);
    assert.deepEqual([terminal[0].snapshots, terminal[0].reads, terminal[0].reports], [0, 0, 0]);
    assert.equal(terminal[0].stimulus, true);
  }
  for (const step of [3, 6]) {
    const terminal = receipts.find(record => record.case === step && record.detail === 'observed');
    assert.deepEqual([terminal.snapshots, terminal.reads, terminal.reports], [1, 3, 3]);
    assert.equal(f.reports.filter(record => record.custody_scope === 100 + step).length, 3);
  }
});


test('Dataset geometry custody rejects at the deferred check before restoration and notification', t => {
  const f = canvasFixture(t, true), result = [];
  f.canvas.getBoundingClientRect = () => ({...f.css,
    width: parseFloat(f.canvas.style.getPropertyValue('width')) || f.css.width,
    height: parseFloat(f.canvas.style.getPropertyValue('height')) || f.css.height});
  browser.mmltkIntegrationDatasetPixels(200, [10, 10, 224, 200],
    datasetDividers, datasetBars, datasetPaint,
    1, '', [], outcome => result.push(outcome), 104, 4);
  browser.mmltkIntegrationDatasetCustody(4);
  assert.equal(f.canvas.getBoundingClientRect().width, 641);
  assert.deepEqual(result, []);
  f.frames.shift()();
  assert.deepEqual(result, []);
  f.frames.shift()();
  assert.deepEqual(result, []);
  assert.equal(f.canvas.getBoundingClientRect().width, 640);
  f.flushFrames();
  assert.deepEqual(result, ['invalidated']);
  assert.equal(f.allocations.copies, 0);
  assert.equal(f.allocations.reads, 0);
  const receipts = f.reports.filter(record => record.event === 'integration.dataset_custody');
  assert.deepEqual(receipts.map(record => record.detail), ['admitted', 'stimulus', 'deferred', 'invalidated', 'restored', 'drained']);
  assert.equal(receipts[2].geometry_current, false);
  assert.equal(receipts[2].current_width, 641);
  assert.equal(receipts.at(-1).scratch_unchanged, true);
  assert.equal(receipts.at(-1).reports_unchanged, true);
});

function statusBounds() {
  const bounds = Array.from({length:29}, () => [10,10,20,20]);
  bounds[1] = [200,10,40,20];
  bounds[2] = [10,36,120,100];
  bounds[25] = [175,75,35,26];
  bounds[26] = [15,60,110,70];
  bounds[27] = [150,10,40,20];
  return bounds.flat();
}

function statusFocus(f) {
  const ink = [75,185,160];
  f.sampling.raster = (x,y) => Math.min(x,y,39-x,39-y)<9 ? [...ink,255] : [64,64,64,255];
  return [10,10,20,20,0,0,1,0,0,0,0,0,1, 1,1,1, 0,0,0, 0,.5,0,
    7,7,26,26,2,...ink.map(channel=>channel/255)];
}

test('Status diagnostics stay silent and allocate nothing when acceptance is disabled', t => {
  const f = canvasFixture(t, false, false);
  const before = {...f.allocations};
  browser.mmltkIntegrationStatusDraw('navigation.status', [10,10,192,34,0,1,1,0,.5,.3,.3,1]);
  assert.deepEqual(f.allocations, before);
  assert.deepEqual(f.reports, []);
});

test('Status pixel exercise rejects malformed measured geometry before reading the canvas', t => {
  const f = canvasFixture(t, true), results = [];
  browser.mmltkIntegrationStatusExercise(0, [1,2,3], '', result => results.push(result));
  assert.deepEqual(results, [false]);
  assert.equal(f.allocations.reads, 0);
  assert.equal(f.allocations.copies, 0);
});

test('Status selection establishes and releases Control around each shortcut', t => {
  const f = canvasFixture(t, true), results = [], shortcuts = [];
  const bounds = statusBounds();
  bounds.splice(8, 8, 10,50,500,400, 22,140,470,1492);
  bounds.splice(26*4, 4, 22,110,470,320);
  bounds.splice(28*4, 4, 22,140,470,17);
  f.sampling.raster = x => x % 2 ? [220,220,220,255] : [0,0,0,255];
  const dispatch = f.canvas.dispatchEvent;
  let control = false;
  f.canvas.dispatchEvent = event => {
    if (event.type === 'keydown' && ['a', 'c'].includes(event.key)) {
      shortcuts.push([event.key, event.code, control]);
    }
    // Winit emits KeyboardInput before the modifier change for this event.
    if (event.type === 'keydown' || event.type === 'keyup') control = event.ctrlKey;
    return dispatch(event);
  };
  browser.mmltkIntegrationStatusExercise(3, bounds, '', result => results.push(result));
  f.flushMicrotasks();
  f.flushFrames();
  assert.deepEqual(results, [true]);
  assert.deepEqual(shortcuts, [['a','KeyA',true], ['c','KeyC',true]]);
  assert.equal(control, false);
  assert.deepEqual(f.keys.filter(([, key]) => key === 'Control'), [
    ['keydown','Control',true], ['keyup','Control',false],
    ['keydown','Control',true], ['keyup','Control',false],
  ]);
});

test('Status reverse traversal establishes Shift and releases it before Escape', t => {
  const f = canvasFixture(t, true), results = [], shortcuts = [];
  const bounds = statusBounds();
  const facts = statusFocus(f);
  const dispatch = f.canvas.dispatchEvent;
  let shift = false;
  f.canvas.dispatchEvent = event => {
    if (event.type === 'keydown' && ['Tab', 'Escape'].includes(event.key)) {
      shortcuts.push([event.key, shift]);
    }
    if (event.type === 'keydown' || event.type === 'keyup') shift = event.shiftKey;
    return dispatch(event);
  };
  browser.mmltkIntegrationStatusDraw('status.close', facts);
  browser.mmltkIntegrationStatusExercise(13, bounds, 'status.close', result => results.push(result));
  f.flushFrames();
  assert.deepEqual(results, [true]);
  assert.deepEqual(shortcuts, [['Tab',true], ['Escape',false]]);
  assert.equal(shift, false);
});

test('Status focus evidence waits for the requested widget draw before sampling and input', t => {
  const f = canvasFixture(t, true), results = [];
  const bounds = statusBounds();
  const facts = statusFocus(f);
  browser.mmltkIntegrationStatusExercise(13, bounds, 'status.close', result => results.push(result));
  browser.mmltkIntegrationStatusDraw('navigation.status', facts);
  browser.mmltkIntegrationStatusDraw('status.close', [...facts.slice(0,12),0]);
  assert.deepEqual(f.frames, [], 'unsettled focus schedules no frame polling');
  assert.equal(f.allocations.reads, 0);
  assert.deepEqual(f.keys, []);
  browser.mmltkIntegrationStatusDraw('status.close', facts);
  browser.mmltkIntegrationStatusDraw('status.close', facts);
  assert.equal(f.frames.length, 1, 'one focused draw releases the presentation handoff');
  assert.equal(f.allocations.reads, 0);
  f.flushFrames();
  assert.deepEqual(results, [true]);
  assert.equal(f.reports.filter(record => record.event === 'integration.status.paint_draw').length, 1);
  assert.equal(f.reports.find(record => record.event === 'integration.status.focus_pixels').ink > 10, true);
});

for (const retirement of ['reset', 'disable', 'restore']) {
  test(`Status focus wait loses custody on ${retirement}`, t => {
    const f = canvasFixture(t, true), results = [];
    const bounds = statusBounds();
    browser.mmltkIntegrationStatusExercise(13, bounds, 'status.close', result => results.push(result));
    if (retirement === 'reset') browser.mmltkIntegrationResetScenario();
    else if (retirement === 'disable') browser.mmltkIntegrationDriver(false);
    else browser.mmltkIntegrationStatusRestore();
    browser.mmltkIntegrationStatusDraw('status.close', [10,10,20,20,0,0,1,0,0,0,0,0,1]);
    f.flushFrames();
    assert.deepEqual(results, [false]);
    assert.equal(f.allocations.reads, 0);
    assert.deepEqual(f.keys, []);
  });
}

test('Status focus evidence rejects focus loss before presentation', t => {
  const f = canvasFixture(t, true), results = [];
  const bounds = statusBounds();
  browser.mmltkIntegrationStatusExercise(13, bounds, 'status.close', result => results.push(result));
  browser.mmltkIntegrationStatusDraw('status.close', [10,10,20,20,0,0,1,0,0,0,0,0,1]);
  browser.mmltkIntegrationStatusDraw('status.close', [10,10,20,20,0,0,1,0,0,0,0,0,0]);
  f.flushFrames();
  assert.deepEqual(results, [false]);
  assert.equal(f.allocations.reads, 0);
  assert.deepEqual(f.keys, []);
});

test('Status modal evidence requires current input and matching overlay draw geometry', t => {
  const f = statusSemanticFixture(t), results = [], inputs = [];
  f.canvas.dispatchEvent = event => { inputs.push([event.type,event.pointerType]); return true; };
  const bounds = statusBounds();
  const facts = [10,10,20,20,0,0,1,0,0,0,0,0,0];
  f.sampling.raster = x => x % 2 ? [220,220,220,255] : [0,0,0,255];
  browser.mmltkIntegrationStatusDraw('status.close', facts);
  f.input('pointermove');
  browser.mmltkIntegrationStatusExercise(40, bounds, '', result => results.push(result));
  assert.deepEqual(f.frames, [], 'an overlay drawn before hover is stale');
  browser.mmltkIntegrationStatusDraw('status.close', [15,...facts.slice(1)]);
  assert.deepEqual(f.frames, [], 'a different overlay position cannot release the read');
  assert.equal(f.allocations.reads, 0);
  browser.mmltkIntegrationStatusDraw('status.close', facts);
  f.flushFrames();
  assert.deepEqual(results, [true]);
  assert.equal(f.reports.find(record => record.event === 'integration.status.modal_pixels').ink > 8, true);
  assert.deepEqual(f.reports.find(record => record.event === 'integration.status.outside').target, [175,75,35,26]);
  assert.deepEqual(inputs, [
    ['pointerdown','touch'], ['pointerup','touch'],
  ], 'outside touch preserves the hover-open panel until activation');
});

test('Status healthy header evidence waits for the last-notice removal draw', t => {
  const f = canvasFixture(t, true), results = [];
  const bounds = statusBounds();
  bounds.splice(0,12,330,9,152,34,530,9,90,34,0,0,0,0);
  bounds.splice(27*4,4,485,9,42,34);
  const facts = [330,9,152,34,0,0,1,1,.5,.5,.5,0,0,1,1,1,0,0,0,0,160/255,64/255];
  f.sampling.raster = (x,y) => x>=376 && x<383 && y>=22 && y<29 ? [0,160,64,255] : [128,128,128,255];
  browser.mmltkIntegrationStatusDraw('navigation.status', [...facts.slice(0,5),1,...facts.slice(6)]);
  browser.mmltkIntegrationStatusExercise(32, bounds, '', result => results.push(result));
  assert.deepEqual(f.frames, [], 'the previous alert cannot satisfy a healthy draw');
  assert.equal(f.allocations.reads, 0);
  browser.mmltkIntegrationStatusDraw('navigation.status', facts);
  f.flushFrames();
  assert.deepEqual(results, [true]);
  const observations = f.reports.filter(record => record.event === 'integration.status.healthy');
  assert.equal(observations.length, 1);
  assert.deepEqual([observations[0].a, observations[0].b], ['152','90']);
});

test('Status deferred input completion loses custody when the accepted session is retired', t => {
  const f = canvasFixture(t, true), results = [];
  const bounds = statusBounds();
  bounds[8]=0; bounds[9]=0; bounds[10]=0; bounds[11]=0;
  browser.mmltkIntegrationStatusExercise(4, bounds, '', result => results.push(result));
  browser.mmltkIntegrationInitialize(false);
  f.flushFrames();
  assert.deepEqual(results, [false]);
  assert.equal(f.allocations.reads, 0);
});


for (const invalid of [NaN, Infinity, -1]) {
  test(`Status rejects invalid measured extents before input or sampling: ${invalid}`, t => {
    const f = canvasFixture(t, true), results = [];
    const bounds = statusBounds();
    bounds[2] = invalid;
    browser.mmltkIntegrationStatusExercise(4, bounds, '', result => results.push(result));
    assert.deepEqual(results, [false]);
    assert.equal(f.allocations.reads, 0);
    assert.deepEqual(f.events, []);
  });
}

test('Status Escape latch handoff stays inside before a real leave and reentry', t => {
  const f = canvasFixture(t, true), results = [], moves = [];
  document.getElementById = id => id === 'accessible.navigation.status' ? {getAttribute: () => 'false'} : null;
  const dispatch = f.canvas.dispatchEvent;
  f.canvas.dispatchEvent = event => { if(event.type === 'pointermove') moves.push([event.clientX,event.clientY]); return dispatch(event); };
  const bounds = statusBounds();
  bounds.splice(8,4,0,0,0,0);
  browser.mmltkIntegrationStatusExercise(4, bounds, '', result => results.push(result));
  assert.deepEqual(moves, [[20,20]]);
  assert.deepEqual(results, []);
  f.flushFrames();
  assert.deepEqual(moves, [[20,20],[3,461],[20,20]]);
  assert.deepEqual(results, [true]);
  assert.equal(f.reports.filter(record=>record.event === 'integration.status.latch').length, 1);
});

test('Status rejects an inside-region hover reopen before issuing reentry input', t => {
  const f = canvasFixture(t, true), results = [];
  document.getElementById = id => id === 'accessible.navigation.status' ? {getAttribute: () => 'true'} : null;
  const bounds = statusBounds();
  bounds.splice(8,4,0,0,0,0);
  browser.mmltkIntegrationStatusExercise(4, bounds, '', result => results.push(result));
  f.flushFrames();
  assert.deepEqual(results, [false]);
  assert.equal(f.reports.filter(record=>record.event === 'integration.status.latch').length, 0);
});

test('Status driver cancellation settles once and prevents deferred reentry', t => {
  const f = canvasFixture(t, true), results = [];
  const bounds = statusBounds();
  bounds.splice(8,4,0,0,0,0);
  browser.mmltkIntegrationStatusExercise(4, bounds, '', result => results.push(result));
  browser.mmltkIntegrationDriver(false);
  const afterCancellation = f.events.length;
  f.flushFrames();
  assert.deepEqual(results, [false]);
  assert.equal(f.events.length, afterCancellation);
});


test('Status explicit failure restoration cancels its pending frame chain', t => {
  const f = canvasFixture(t, true), results = [];
  const bounds = statusBounds();
  bounds.splice(8,4,0,0,0,0);
  browser.mmltkIntegrationStatusExercise(4, bounds, '', result => results.push(result));
  browser.mmltkIntegrationStatusRestore();
  const afterRestoration = f.events.length;
  f.flushFrames();
  assert.deepEqual(results, [false]);
  assert.equal(f.events.length, afterRestoration);
});

function statusSemanticFixture(t) {
  const fixture = canvasFixture(t, true);
  const observers = [];
  fixture.install('MutationObserver', class {
    constructor(callback) { this.callback = callback; this.pending = []; observers.push(this); }
    observe() { this.active = true; }
    takeRecords() { const records = this.pending; this.pending = []; return records; }
    disconnect() { this.active = false; }
  });
  const controls = ['navigation.status', 'status.close', 'status.1.copy', 'status.1.detail', 'status.1.dismiss'];
  const nodes = controls.map(id => {
    const attributes = {'data-iced-control':id};
    if (id === 'navigation.status') attributes['aria-expanded'] = 'true';
    if (id.startsWith('status.1.')) attributes['aria-description'] =
      'Train · Error\nOperation failed\n\nCUDA out of memory: first line\nAllocation 40: CUDA memory\nCUDA allocation failed: last line';
    return {getAttribute: name => attributes[name] ?? null};
  });
  const root = {children:nodes, firstElementChild:nodes[0]};
  document.getElementById = id => id === 'status.accessibility' ? root : id === 'accessible.navigation.status' ? nodes[0] : null;
  const bounds = statusBounds();
  return {...fixture, observers, nodes, bounds};
}

test('Status semantic nodes survive unrelated input and reject identity replacement', t => {
  const f = statusSemanticFixture(t), results = [];
  for (let repeat = 0; repeat < 2; repeat++) {
    browser.mmltkIntegrationStatusExercise(5, f.bounds, '', result => results.push(result));
    assert.equal(f.observers.at(-1).active, true);
    f.flushFrames();
    assert.equal(f.observers.at(-1).active, false);
  }
  assert.deepEqual(results, [true, true]);
  f.nodes[3] = {...f.nodes[3]};
  browser.mmltkIntegrationStatusExercise(5, f.bounds, '', result => results.push(result));
  assert.deepEqual(results, [true, true, false]);
  assert.equal(f.allocations.reads, 0);
});

for (const delivered of [false, true]) {
  test(`Status unchanged-content evidence catches semantic mutation, delivered=${delivered}`, t => {
    const f = statusSemanticFixture(t), results = [];
    browser.mmltkIntegrationStatusExercise(5, f.bounds, '', result => results.push(result));
    const observer = f.observers[0];
    if (delivered) observer.callback([{type:'attributes'}]);
    else observer.pending.push({type:'childList'});
    f.flushFrames();
    assert.deepEqual(results, [false]);
    assert.equal(observer.active, false);
  });
}

test('Status semantic evidence retires its observer with the accepted session', t => {
  const f = statusSemanticFixture(t), results = [];
  browser.mmltkIntegrationStatusExercise(5, f.bounds, '', result => results.push(result));
  browser.mmltkIntegrationInitialize(false);
  assert.equal(f.observers[0].active, false);
  f.flushFrames();
  assert.deepEqual(results, [false]);
});


for (const revision of [2, 3]) test(`active compile resize presents current native state without input, revision=${revision}`, t => {
  const f = canvasFixture(t, true);
  window.innerWidth = 1280; window.innerHeight = 1024;
  assert.equal(browser.mmltkIntegrationCompileResize(0, 1, 2, true), true);
  const requested = f.reports.find(value => value.event === 'integration.compile_resize_requested');
  assert.equal(requested.generation, 1);
  assert.deepEqual(requested.viewport, [1280, 1024]);
  assert.equal(f.events.length, 0);
  assert.equal(browser.mmltkIntegrationCompileResize(0, 1, 3, false), false);
  assert.equal(f.reports.at(-1).reason, 'root');
  f.css.width = f.canvas.width = 480; f.css.height = f.canvas.height = 900;
  window.mmltkIcedWindowState = {extent: [480, 900]};
  const transition = {event: 'iced.window.redraw', sequence: 4, width: 480, height: 900, pending_resize: false};
  window.mmltkIntegrationWindowTrace(transition);
  browser.mmltkIntegrationCompileRoot(1, revision, 0, 0, 480, 900, 1);
  assert.equal(browser.mmltkIntegrationCompileResize(0, 1, 3, false), false);
  window.mmltkIntegrationWindowTrace({event: 'iced.window.root', sequence: 5, root: [0, 0, 480, 900]});
  window.mmltkIntegrationWindowTrace({...transition, event: 'iced.window.presented', sequence: 6});
  assert.equal(browser.mmltkIntegrationCompileResize(0, 1, 1, false), false);
  assert.equal(f.reports.at(-1).reason, 'native-state');
  assert.equal(f.reports.at(-1).before_revision, 2);
  assert.equal(browser.mmltkIntegrationCompileResize(0, 1, revision + 1, false), false);
  assert.equal(f.reports.at(-1).reason, 'native-state');
  assert.equal(browser.mmltkIntegrationCompileResize(0, 1, revision, false), true);
  assert.equal(f.events.length, 0);
  const report = f.reports.find(value => value.event === 'integration.compile_resize');
  assert.equal(JSON.parse(report.detail).inputs, 0);
  assert.equal(JSON.parse(report.detail).root_revision, revision);
  assert.equal(JSON.parse(report.detail).ui_root_sequence, 5);
  assert.equal(browser.mmltkIntegrationCompileResize(1, 1, 3, true), true);
  f.input('wheel');
  f.css.width = f.canvas.width = 960; f.css.height = f.canvas.height = 720;
  window.mmltkIcedWindowState.extent = [960, 720];
  browser.mmltkIntegrationCompileRoot(1, 4, 0, 0, 960, 720, 1);
  window.mmltkIntegrationWindowTrace({event: 'iced.window.root', sequence: 7, root: [0, 0, 960, 720]});
  window.mmltkIntegrationWindowTrace({...transition, event: 'iced.window.presented', sequence: 8, width: 960, height: 720});
  assert.equal(browser.mmltkIntegrationCompileResize(1, 1, 4, false), false);
  assert.equal(f.reports.at(-1).reason, 'input');
  assert.equal(f.reports.at(-1).inputs, 1);
});

for (const {name, submit, observed, event, failure} of [
  {
    name: 'Screen',
    submit: (receipt, key, done, borrowed) => browser.mmltkIntegrationScreenPixels(receipt, key, 'Initial', '{}',
      borrowed ?? [0,1024,768,0,0,1024,768,1,1,160,96,8], borrowed ?? [20,30,128,96],
      borrowed ?? [50,45,80,64], borrowed ?? [], borrowed ?? [], false, done),
    observed: ['observed', 1, 1], event: 'integration.screen.draw', failure: 'integration.screen.probe_error',
  },
  {
    name: 'Review',
    submit: (receipt, key, done, borrowed) => browser.mmltkIntegrationReviewPixels(receipt, key, 'Clean',
      borrowed ?? [1,1, 2,2, 3,3, 4,4, 5,5], done),
    observed: ['observed', 5, 5], event: 'integration.live.review_pixels', failure: 'integration.failure',
  },
]) {
  const control = 'live.crop.preview';
  const draw = key => browser.mmltkIntegrationReceipt(control, key, largeSource, largePresentation);
  const invalidated = ['invalidated', 0, 0];
  for (const timing of ['frame', 'microtask']) {
    test(`Live ${name} settles a queued ${timing} when only the driver retires`, t => {
      const f = canvasFixture(t, true), results = [];
      draw('');
      const receipt = browser.mmltkIntegrationProbe(control);
      if (timing === 'microtask') window.mmltkIntegrationWindowTrace({event:'iced.window.presented', sequence:1});
      const request = () => submit(receipt, '', (...values) => results.push(values));
      f.sampling.pixel = x => x === 5 ? [0,0,0,255] : [255,0,0,255];
      request();
      assert.equal(f.frames.length, Number(timing === 'frame'));
      assert.equal(f.microtasks.length, Number(timing === 'microtask'));
      assert.deepEqual(results, []);
      browser.mmltkIntegrationDriver(false);
      assert.deepEqual(results, [invalidated]);
      browser.mmltkIntegrationDriver(true);
      f.flushMicrotasks();
      f.flushFrames();
      assert.deepEqual(results, [invalidated]);
      assert.equal(f.allocations.copies, 0);
      assert.equal(f.allocations.reads, 0);
      assert.deepEqual(f.reports, []);

      request();
      if (timing === 'microtask') f.flushMicrotasks();
      else f.flushFrames();
      assert.deepEqual(results, [invalidated, observed]);
      assert.deepEqual(f.reports.map(record => record.event), [event]);
      assert.equal(f.allocations.copies, 1);
      request();
      browser.mmltkIntegrationInitialize(false);
      browser.mmltkIntegrationDriver(false);
      f.flushMicrotasks();
      f.flushFrames();
      assert.deepEqual(results, [invalidated, observed, invalidated]);
      assert.equal(f.allocations.copies, 1);
      assert.equal(f.reports.length, 1);
    });
  }

  test(`Live ${name} admits an exact draw before copying and rechecks it before readback`, t => {
    const f = canvasFixture(t, true, false), results = [];
    const done = (...values) => results.push(values);
    const borrowed = {[Symbol.iterator]() { assert.fail('unexpected Wasm slice copy'); }};
    draw('first');
    const receipt = browser.mmltkIntegrationProbe(control);
    submit(receipt, 'first', done, borrowed);
    browser.mmltkIntegrationDriver(true);
    submit(undefined, 'first', done, borrowed);
    submit(browser.mmltkIntegrationProbe('absent'), 'first', done, borrowed);
    submit(receipt, '', done, borrowed);
    assert.deepEqual(results, Array(4).fill(invalidated));
    assert.deepEqual(f.frames, []);
    assert.deepEqual(f.microtasks, []);

    submit(receipt, 'first', done);
    draw('second');
    f.flushFrames();
    const second = browser.mmltkIntegrationProbe(control);
    submit(second, 'second', done);
    ++f.css.x;
    f.flushFrames();
    assert.deepEqual(results, Array(6).fill(invalidated));
    assert.equal(f.allocations.copies, 0);
    assert.equal(f.allocations.reads, 0);
    assert.deepEqual(f.reports, []);

    draw('second');
    submit(browser.mmltkIntegrationProbe(control), 'second', done);
    draw('second');
    f.sampling.error = new Error('unavailable canvas');
    f.flushFrames();
    assert.deepEqual(results.at(-1), ['failed', 0, 0]);
    assert.equal(results.length, 7);
    assert.equal(f.allocations.reads, 1);
    assert.deepEqual(f.reports.map(record => record.event), [failure]);
  });
}

test('screen canvas evidence retains source coordinates and expires with its GPU draw', t => {
  const f = canvasFixture(t, true);
  const control = 'live.crop.preview', image = [20,30,128,96], crop = [50,45,80,64];
  const facts = [0,1024,768,0,0,1024,768,1,1,160,96,8];
  const revision = 2n ** 53n + 1n, previous = revision - 1n;
  const key = `selected draw ${revision}`;
  const fields = `{"session":${revision+1n},"input":${previous},"product":${revision},"presentation":${revision+2n},"coordinates":${revision+3n},"graphics":{"frame_revision":${revision}}}`;
  const outcomes = [];
  const probe = (host, receipt = browser.mmltkIntegrationProbe(control)) => browser.mmltkIntegrationScreenPixels(receipt,
    key,'Initial',fields,facts,image,crop,[],[],host,(...outcome) => outcomes.push(outcome));
  const draw = selected => browser.mmltkIntegrationReceipt(control, selected, revision, 11n);
  draw(key);
  const delivered = [];
  browser.mmltkIntegrationReviewInput(browser.mmltkIntegrationProbe(control), '', [40,50,40,50],
    result => delivered.push(result));
  f.flushMicrotasks();
  assert.deepEqual(delivered, [], 'DOM dispatch cannot advance review and scroll away the clicked control');
  f.frames.shift()();
  assert.deepEqual(delivered, [], 'the interaction must settle before the next review action');
  f.flushFrames();
  assert.deepEqual(delivered, [true]);
  browser.mmltkIntegrationPresentationSettled(outcome => {
    assert.equal(outcome, 'observed');
    probe(false);
  });
  assert.equal(outcomes.length,0, 'encoding a draw does not prove its canvas pixels are visible');
  f.frames.shift()();
  assert.equal(outcomes.length,0, 'picker overlays require the presentation cycle to finish');
  f.flushFrames();
  assert.equal(outcomes.pop()[0],'observed');
  const sampled = {...f.allocations};
  const replaced = browser.mmltkIntegrationProbe(control);
  probe(false, replaced);
  draw(`selected draw ${previous}`);
  f.flushFrames();
  assert.equal(outcomes.pop()[0],'invalidated', 'replacement before presentation invalidates the pending observation');
  probe(false, replaced);
  assert.equal(outcomes.pop()[0],'invalidated');
  probe(false); // The replacement was already mounted when this stale request arrived.
  assert.equal(outcomes.pop()[0],'invalidated');
  assert.equal(f.allocations.copies,sampled.copies);
  assert.equal(f.allocations.reads,sampled.reads);

  draw(key);
  const resized = browser.mmltkIntegrationProbe(control);
  const originalQuery = document.querySelector;
  document.querySelector = () => ({...f.canvas});
  probe(false, resized);
  f.flushFrames();
  assert.equal(outcomes.pop()[0],'invalidated');
  assert.equal(f.allocations.copies,sampled.copies);
  assert.equal(f.allocations.reads,sampled.reads);
  document.querySelector = originalQuery;

  draw(key);
  probe(false);
  draw(key); // Another redraw of the same receipt and geometry remains observable.
  f.flushFrames();
  assert.equal(outcomes.pop()[0],'observed');
  const record = f.reports.find(r => r.event === 'integration.screen.draw');
  assert.ok(f.lines.at(-1).includes(fields.slice(1,-1)));
  assert.equal(f.allocations.copies,2);
  assert.deepEqual(new Set(record.samples.map(p => p[2])),new Set(['clean','shaded','marker','handle']));
  for (const [x,y] of record.samples) assert.ok(x>=0 && y>=0 && x<1024 && y<768);

  for (const [boxes,joints] of [[[],[40,328,56,344]],[[0,320,160,640],[]]]) {
    browser.mmltkIntegrationScreenPixels(browser.mmltkIntegrationProbe(control),
      key,'Center',fields,[1,1024,768,192,64,640,640,1,0,160,96,0],image,crop,
      boxes,joints,false,(...outcome) => outcomes.push(outcome));
    f.flushFrames();
    assert.equal(outcomes.pop()[0],'observed');
    const analyzed = f.reports.at(-1);
    assert.ok(analyzed.samples.filter(sample => sample[2] === 'clean').length >= 4);
    assert.equal(analyzed.samples.filter(sample => sample[2] === 'edge').length,2);
    assert.ok(analyzed.samples.every(([x,y]) => Math.abs(x-240)>8 || Math.abs(y-400)>8));
  }

  const reported = f.reports.length;
  f.sampling.pixel = () => {
    document.querySelector = () => ({...f.canvas});
    return [64,64,64,255];
  };
  probe(false);
  f.flushFrames();
  assert.equal(outcomes.pop()[0],'invalidated');
  assert.equal(f.reports.length,reported);
  document.querySelector = originalQuery;
  const prior = {...f.allocations};
  probe(true);
  f.flushFrames();
  assert.equal(outcomes.pop()[0],'observed');
  assert.deepEqual(f.reports.at(-1).samples,[]);
  for (const allocation of ['copies','reads','scratch']) assert.equal(f.allocations[allocation],prior[allocation]);

  draw(key);
  window.mmltkIntegrationWindowTrace({event: 'iced.window.presented', sequence: 1});
  f.sampling.pixel = () => [64,64,64,255];
  probe(false);
  f.flushMicrotasks();
  assert.equal(outcomes.pop()[0], 'observed', 'submitted live draw is readable before the next animation callback');
  probe(false);
  draw('next live frame');
  f.flushMicrotasks();
  assert.equal(outcomes.pop()[0], 'invalidated', 'a newer draw cannot donate pixels after submission');
});
