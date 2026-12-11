import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {runInNewContext} from 'node:vm';
import test from 'node:test';

function fixture() {
  const window = {}, timers = new Map();
  let next = 0;
  const source = readFileSync(new URL('../src/gui_inspector.mjs', import.meta.url), 'utf8')
    .replaceAll('export function ', 'function ');
  const api = runInNewContext(`${source}\n({install, uninstall, complete, wantsProducts});`, {
    window, innerWidth: 1000, innerHeight: 800, devicePixelRatio: 2,
    document: {
      getElementById: () => null,
      querySelector: () => ({width:1800, height:1400, getBoundingClientRect: () => ({x: 10, y: 20, width: 900, height: 700})}),
    },
    setTimeout: callback => { timers.set(++next, callback); return next; },
    clearTimeout: id => timers.delete(id),
  });
  return {window, api, timers};
}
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
test('GUI inspector recovers after timeouts and discards stale completions', async () => {
  const f = fixture(), requests = [];
  f.api.install(id => requests.push(id));
  const first = f.window.mmltkInspector.layout();
  const refused = assert.rejects(first, /timed out/);
  f.timers.values().next().value();
  await refused;
  const second = f.window.mmltkInspector.layout();
  f.api.complete(requests[0], [], false, 1, '1');
  const disconnected = assert.rejects(second, /disconnected/);
  f.api.uninstall();
  await disconnected;
  f.api.install(id => requests.push(id));
  const third = f.window.mmltkInspector.layout();
  f.api.complete(requests.at(-1), [], false, 1, '2');
  assert.equal((await third).revision, '2');
  f.api.uninstall();
});
