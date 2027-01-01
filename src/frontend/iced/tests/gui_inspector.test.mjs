import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {runInNewContext} from 'node:vm';
import test from 'node:test';

function fixture(globals = {}) {
  const window = globals.window ?? {}, timers = new Map();
  let next = 0;
  const source = readFileSync(new URL('../src/gui_inspector.mjs', import.meta.url), 'utf8')
    .replaceAll('export function ', 'function ');
  const api = runInNewContext(`${source}\n({install, uninstall, observe, complete, wantsNodes, wantsProducts});`, {
    window, innerWidth: 1000, innerHeight: 800, devicePixelRatio: 2,
    document: {
      getElementById: () => null,
      querySelector: () => ({width:1800, height:1400, getBoundingClientRect: () => ({x: 10, y: 20, width: 900, height: 700})}),
    },
    setTimeout: callback => { timers.set(++next, callback); return next; },
    clearTimeout: id => timers.delete(id),
    ...globals,
  });
  return {window, api, timers};
}
test('submitted workspace products retain their own draws and canvas attachments', async () => {
  class GPUTexture { createView() { return {}; } }
  class GPUCanvasContext {
    texture = new GPUTexture();
    getCurrentTexture() { return this.texture; }
    markWorkspaceFrame() {}
  }
  class GPURenderPassEncoder {
    setPipeline() {}
    draw() {}
  }
  class GPUCommandEncoder {
    beginRenderPass() { return new GPURenderPassEncoder(); }
    finish() { return {}; }
  }
  class GPUDevice { createCommandEncoder() { return new GPUCommandEncoder(); } }
  class GPUQueue { submit() { return 'submitted'; } }
  const callbacks = new Map(), context = new GPUCanvasContext(), device = new GPUDevice(), queue = new GPUQueue();
  let observer;
  const window = {GPUTexture, GPUCanvasContext, GPURenderPassEncoder, GPUCommandEncoder, GPUDevice, GPUQueue,
    addEventListener: (name, fn) => callbacks.set(name, fn), removeEventListener: name => callbacks.delete(name)};
  const document = {getElementById: () => null, querySelector: () => ({getContext: () => context}),
    dispatchEvent: event => { observer = event.detail; }};
  const f = fixture({window, document, performance, queueMicrotask, CustomEvent: class {
    constructor(_, {detail}) { this.detail = detail; }
  }});
  f.api.install(() => {});
  const frames = [], restore = [], marks = [], submitted = [], result = {};
  const original = GPUQueue.prototype.submit;
  window.mmltkInspector.observeWorkspace(frames, restore, result, frame => marks.push(frame), {
    submitted: (frame, product, pass, draw) => submitted.push([frame.submission, product.publication, pass, draw, product.fd_verified])
  });
  const view = context.getCurrentTexture().createView();
  const encoder = () => device.createCommandEncoder({label: 'iced_wgpu encoder'});
  function render(buffer, attachment, draws) {
    const pass = buffer.beginRenderPass({label: 'iced_wgpu render pass', colorAttachments: [attachment]});
    pass.setPipeline({label: 'mmltk presentation pipeline'});
    for (let i = 0; i < draws; ++i) pass.draw();
  }
  function product(publication, trusted) {
    const fields = {arena: 'aa', backing: 'bb', kind: '1', source: '31', publication, slot: 0};
    callbacks.get('gpuexternaltextureframe')({isTrusted: trusted, detail: {identity: 'aa:0:0:1:31:' + publication + ':0:0:bb'}});
    observer.product(fields);
  }
  const buffer = encoder();
  render(buffer, {view: {}, storeOp: 'store'}, 1);
  render(buffer, {view, storeOp: 'store'}, 2);
  render(buffer, {view: {}, resolveTarget: view}, 1);
  render(buffer, {view, storeOp: 'store'}, 0);
  const unsubmitted = encoder();
  render(unsubmitted, {view, storeOp: 'store'}, 1);
  unsubmitted.finish();
  assert.equal(queue.submit([buffer.finish()]), 'submitted');
  context.markWorkspaceFrame(0, 1, 0, 2, 0, 3, 0, 4, 1);
  product('10', true); product('11', true); product('12', false); product('13', true);
  assert.deepEqual(submitted, [[1, '10', 0, 0, true], [1, '11', 1, 0, true], [1, '12', 1, 1, false], [1, '13', 2, 0, true]]);
  const passes = marks[0].pass_records;
  assert.deepEqual(Array.from(passes, pass => Array.from(pass.products, item => item.publication)), [['10'], ['11','12'], ['13'], []]);
  assert.deepEqual(Array.from(passes, pass => pass.canvas_target?.attachment ?? null), [null, 'color', 'resolve', 'color']);
  assert.equal(frames[1].submission, null);
  assert.equal(frames[1].pass_records[0].products.length, 0);
  queue.submit([]);
  product('14', true);
  await Promise.resolve();
  product('15', true);
  assert.equal(submitted.length, 4);
  assert.equal(result.instrumentation_error, undefined);
  const outerObserver = observer;
  const plain = [], plainRestore = [];
  window.mmltkInspector.observeWorkspace(plain, plainRestore, {}, () => {});
  const plainBuffer = encoder();
  render(plainBuffer, {view: context.getCurrentTexture().createView(), storeOp: 'store'}, 1);
  queue.submit([plainBuffer.finish()]);
  product('16', true);
  assert.equal(plain[0].pass_records[0].image_draws, 1);
  assert.equal('products' in plain[0].pass_records[0], false);
  for (const undo of plainRestore.reverse()) undo();
  assert.equal(observer, outerObserver);
  const later = encoder();
  render(later, {view: context.getCurrentTexture().createView(), storeOp: 'store'}, 1);
  queue.submit([later.finish()]);
  product('17', true);
  assert.deepEqual(submitted.slice(4), [[3, '16', 0, 0, true], [4, '17', 0, 0, true]]);
  for (const undo of restore.reverse()) undo();
  assert.equal(GPUQueue.prototype.submit, original);
  assert.equal(callbacks.size, 0);
  assert.equal(observer, null);
  f.api.uninstall();
});
test('GUI inspector can observe the canvas alone and upgrade a pending traversal', async () => {
  const f = fixture(), requests = [];
  f.api.install(id => requests.push(id));
  const inspector = f.window.mmltkInspector;
  const canvas = inspector.layout({nodes:false});
  assert.equal(f.api.wantsNodes(requests[0]), false);
  f.api.complete(requests[0], [], false, 1, '6');
  assert.deepEqual(Array.from((await canvas).canvas), [10, 20, 900, 700]);
  assert.equal(f.timers.size, 0);
  const pending = inspector.layout({nodes:false});
  assert.equal(inspector.layout(), pending);
  assert.equal(requests.length, 2);
  assert.equal(f.api.wantsNodes(requests[1]), true);
  f.api.complete(requests[1], [{id:'x', bounds:[1,2,3,4]}], false, 1, '7');
  assert.equal((await pending).nodes[0].id, 'x');
  assert.equal(f.api.wantsNodes(requests[1]), false);
  f.api.uninstall();
});
test('GUI inspector coalesces pending traversals and converts clipping to CSS pixels', async () => {
  const f = fixture(), requests = [];
  f.api.install(id => requests.push(id));
  const first = f.window.mmltkInspector.layout();
  assert.equal(f.window.mmltkInspector.layout(), first);
  assert.equal(requests.length, 1);
  f.api.complete(requests[0], [{id: 'control', bounds: [2, 4, 6, 8], visible: [2, 6, 6, 6]}], false, 1.5, '42');
  const layout = await first;
  assert.equal(layout.kind, 'iced-operation-tree');
  assert.deepEqual(Array.from(layout.nodes[0].css), [13, 26, 9, 12]);
  assert.deepEqual(Array.from(layout.nodes[0].visible), [13, 29, 9, 9]);
  assert.equal(f.timers.size, 0);
  f.api.uninstall();
  assert.equal(f.window.mmltkInspector, undefined);
});
test('requested draw facts keep exact identities and transform a backed tile to CSS coordinates', async () => {
  const f = fixture(), requests = [];
  f.api.install(id => requests.push(id));
  const layout = f.window.mmltkInspector.layout();
  assert.equal(f.api.wantsProducts(requests[0]), false);
  assert.equal(f.window.mmltkInspector.layout({products:true}), layout);
  assert.equal(f.api.wantsProducts(requests[0]), true);
  const source = '18446744073709551615';
  f.api.complete(requests[0], [], false, 1, '5', {slot:{x:40, y:80, source}, epoch:source});
  const {products} = await layout;
  assert.deepEqual([products.slot.x, products.slot.y, products.slot.source, products.epoch], [30,60,source,source]);
  f.api.uninstall();
});
test('studio observations are optional and preserve exact captured identifiers', async () => {
  const f = fixture(), requests = [];
  f.api.install(id => requests.push(id));
  const normal = f.window.mmltkInspector.layout();
  f.api.complete(requests[0], [], false, 1, '6');
  assert.equal('studio' in await normal, false);
  const capture = f.window.mmltkInspector.layout({products:true});
  const studio = {elapsedMs: 50, settingsRevision: '18446744073709551615', effects: ['queued LiveStop 13']};
  f.api.complete(requests[1], [], false, 1, '7', {studio});
  const result = await capture;
  assert.equal(result.studio, studio);
  assert.equal(result.products.studio, studio);
  f.api.uninstall();
});
test('GUI inspector recovers after timeouts and discards stale completions', async () => {
  const f = fixture(), requests = [];
  f.api.install(id => requests.push(id));
  const first = f.window.mmltkInspector.layout();
  f.api.observe(requests[0], 'measuring');
  const refused = assert.rejects(first, /timed out \(measuring\)/);
  const staleTimer = f.timers.values().next().value;
  staleTimer();
  await refused;
  assert.equal(f.timers.size, 0);
  const second = f.window.mmltkInspector.layout();
  f.api.complete(requests[0], [], false, 1, '1');
  const disconnected = assert.rejects(second, /disconnected/);
  f.api.uninstall();
  await disconnected;
  f.api.install(id => requests.push(id));
  const third = f.window.mmltkInspector.layout({products:true, nodes:false});
  staleTimer();
  f.api.observe(requests[1], 'late');
  f.api.complete(requests[1], [], false, 1, 'late');
  assert.equal(f.timers.size, 1);
  assert.equal(f.api.wantsProducts(requests[1]), false);
  assert.equal(f.api.wantsProducts(requests[2]), true);
  assert.equal(f.window.mmltkInspector.layout(), third);
  assert.equal(f.api.wantsNodes(requests[2]), true);
  const identity = '18446744073709551611';
  f.api.complete(requests[2], [], false, 1, identity);
  assert.equal((await third).revision, identity);
  assert.equal(f.timers.size, 0);
  f.api.uninstall();
});
