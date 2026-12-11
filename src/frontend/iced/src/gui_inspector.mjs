// Local diagnostics only. A single on-demand traversal, never a redraw hook.
let request, pending, sequence = 0;
function trace(fields) {
  if (typeof dump === 'function') dump(JSON.stringify({event: 'gui.inspector', ...fields}) + '\n');
}
export function uninstall() {
  request = undefined;
  if (pending) { clearTimeout(pending.timer); pending.reject(new Error('Iced inspector disconnected')); }
  pending = undefined;
  delete window.mmltkInspector;
  document.getElementById('mmltk-inspector-highlight')?.remove();
}
export function install(callback) {
  uninstall();
  request = callback;
  window.mmltkInspector = Object.freeze({
    layout({products = false} = {}) {
      if (pending) {
        pending.products ||= products;
        return pending.promise;
      }
      const id = ++sequence;
      let resolve, reject;
      const promise = new Promise((yes, no) => { resolve = yes; reject = no; });
      const timer = setTimeout(() => {
        if (pending?.id === id) {
          const stage = pending.stage;
          pending = undefined;
          reject(new Error(`Iced layout request timed out (${stage})`));
        }
      }, 5000);
      pending = { id, products, promise, resolve, reject, timer, stage: 'queued' };
      trace({stage: 'request', id});
      request(id);
      return promise;
    },
    async highlight(id) {
      document.getElementById('mmltk-inspector-highlight')?.remove();
      if (!id) return;
      const layout = await this.layout();
      const node = layout.nodes.find(node => node.id === id && node.visible);
      if (!node) throw new Error(`Visible Iced control not found: ${id}`);
      const [x, y, width, height] = node.css;
      const marker = document.createElement('div');
      marker.id = 'mmltk-inspector-highlight';
      marker.style.cssText = `position:fixed;left:${x}px;top:${y}px;width:${width}px;height:${height}px;outline:2px solid #ff8c00;background:#ff8c001a;pointer-events:none;z-index:2147483647;box-sizing:border-box`;
      document.body.appendChild(marker);
    },
  });
}
export function observe(id, stage) {
  trace({stage, id, active: pending?.id ?? null});
  if (pending?.id === id) pending.stage = stage;
}
export function wantsProducts(id) { return pending?.id === id && pending.products; }
export function complete(id, nodes, truncated, scale, revision, products) {
  if (pending?.id !== id) return;
  const current = pending;
  pending = undefined;
  clearTimeout(current.timer);
  const canvas = document.querySelector('canvas');
  if (!canvas) { current.reject(new Error('Iced canvas is unavailable')); return; }
  const rect = canvas.getBoundingClientRect();
  const transform = bounds => bounds && [rect.x + bounds[0] * scale, rect.y + bounds[1] * scale, bounds[2] * scale, bounds[3] * scale];
  if (products?.slot) {
    const slot = products.slot;
    slot.x = rect.x + slot.x * rect.width / canvas.width;
    slot.y = rect.y + slot.y * rect.height / canvas.height;
  }
  current.resolve({ ...(products && {products}), version: 1, kind: 'iced-operation-tree', revision, scale, truncated,
    viewport: [innerWidth, innerHeight], devicePixelRatio, canvas: [rect.x, rect.y, rect.width, rect.height],
    nodes: nodes.map(node => ({ ...node, css: transform(node.bounds), visible: transform(node.visible) })),
  });
}
