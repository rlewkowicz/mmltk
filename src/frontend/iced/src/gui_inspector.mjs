// Local inspection. Layout traversals and scoped canvas observations are requested explicitly.
/// Installed bridge callback that requests an explicit Iced layout traversal.
let request;
/// Single outstanding inspector operation shared by concurrent callers.
let pending;
/// Monotonic local request number used to ignore late completions.
let sequence = 0;
/// Emit an inspector diagnostic record when the browser provides a dump sink.
function trace(fields) {
  if (typeof dump === 'function') dump(JSON.stringify({event: 'gui.inspector', ...fields}) + '\n');
}
/// Find the active operation only if its ID matches the caller's request.
function operation(id) {
  return pending?.id === id ? pending : undefined;
}
/// Remove a matching operation and disarm its timeout before settlement.
function takeOperation(id) {
  const current = operation(id);
  if (!current) return;
  pending = undefined;
  clearTimeout(current.timer);
  return current;
}
/// Reject any pending layout and remove the browser bridge and highlight.
export function uninstall() {
  request = undefined;
  takeOperation(pending?.id)?.reject(new Error('Iced inspector disconnected'));
  delete window.mmltkInspector;
  document.getElementById('mmltk-inspector-highlight')?.remove();
}
/// Replace the active inspector bridge and expose scoped observation and layout requests.
export function install(callback) {
  uninstall();
  request = callback;
  window.mmltkInspector = Object.freeze({
    observeWorkspace,
    /// Share a single traversal across callers, merging requested data and timing out after five
    /// seconds.
    layout({products = false, nodes = true} = {}) {
      // Canvas-only observers still require a completed widget operation.
      // A concurrent tree inspector upgrades that same operation before delivery.
      if (pending) {
        pending.products ||= products;
        pending.nodes ||= nodes;
        return pending.promise;
      }
      const id = ++sequence;
      let resolve, reject;
      const promise = new Promise((yes, no) => { resolve = yes; reject = no; });
      const timer = setTimeout(() => {
        const expired = takeOperation(id);
        if (expired) expired.reject(new Error(`Iced layout request timed out (${expired.stage})`));
      }, 5000);
      pending = { id, products, nodes, promise, resolve, reject, timer, stage: 'queued' };
      trace({stage: 'request', id});
      request(id);
      return promise;
    },
    /// Outline a visible control in CSS coordinates or clear the marker when no ID is supplied.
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
/// Record the most recent stage for a matching request's timeout diagnostic.
export function observe(id, stage) {
  trace({stage, id, active: pending?.id ?? null});
  const current = operation(id);
  if (current) current.stage = stage;
}
/// Check whether the active request needs widget nodes.
export function wantsNodes(id) { return operation(id)?.nodes ?? false; }
/// Check whether the active request includes application product evidence.
export function wantsProducts(id) { return operation(id)?.products ?? false; }
/// Resolve the matching request with canvas-relative geometry translated to viewport coordinates.
export function complete(id, nodes, truncated, scale, revision, products) {
  const current = takeOperation(id);
  if (!current) return;
  const canvas = document.querySelector('canvas');
  if (!canvas) { current.reject(new Error('Iced canvas is unavailable')); return; }
  const rect = canvas.getBoundingClientRect();
  /// Convert logical bounds to CSS pixels using the canvas origin and application scale.
  const transform = bounds => bounds && [rect.x + bounds[0] * scale, rect.y + bounds[1] * scale, bounds[2] * scale, bounds[3] * scale];
  if (products?.slot) {
    const slot = products.slot;
    slot.x = rect.x + slot.x * rect.width / canvas.width;
    slot.y = rect.y + slot.y * rect.height / canvas.height;
  }
  current.resolve({ ...(products && {products}), ...(products?.studio && {studio: products.studio}),
    version: 1, kind: 'iced-operation-tree', revision, scale, truncated,
    viewport: [innerWidth, innerHeight], devicePixelRatio, canvas: [rect.x, rect.y, rect.width, rect.height],
    nodes: nodes.map(node => ({ ...node, css: transform(node.bounds), visible: transform(node.visible) })),
  });
}

// Observe the actual Iced encoder only during an explicit local inspection.
/// Observe Iced encoding and workspace submissions until the caller runs the supplied cleanup
/// actions.
function observeWorkspace(frames,restore,result,marked,physical=false) {
   const encoders=new WeakMap(),passes=new WeakMap(),buffers=new WeakMap(),views=new WeakMap();
   let currentTexture,textureId=0,viewId=0,submission=0,encoderCount=0,awaitingMark,submitted,nextPass=0;
   if (physical) {
    const offers=new Map();
    result.peer_history=[];
    /// Record recent trusted base-layer offers by publication for comparison with submitted draws.
    const offer=event=>{
     if (!event.isTrusted) return;
     const [arena,layer,slot,kind,source,publication,,,backing]=event.detail.identity.split(":");
     if (layer!=="0") return;
     offers.set(publication,{arena,slot:Number(slot),kind,source,backing});
     if (offers.size>32) offers.delete(offers.keys().next().value);
     physical.offer?.({kind,source,publication,arena,slot:Number(slot)});
    };
    window.addEventListener("gpuexternaltextureframe",offer,true);
    restore.push(()=>window.removeEventListener("gpuexternaltextureframe",offer,true));
    /// Register or clear the scoped workspace submission observer through the document.
    const watch=detail=>document.dispatchEvent(new CustomEvent("mmltk-workspace-submission-observer",{detail}));
    watch({
     /// Append a peer observation to the current inspection result.
     peer:peer=>result.peer_history.push(peer),
     /// Associate a submitted product with its recorded draw and compare it with the observed offer.
     product:product=>{
      if(!submitted) return;
      if(product.resources) result.resource_totals_at_last_submission=product.resources;
      const passes=submitted.pass_records;
      while(nextPass<passes.length && passes[nextPass].products.length===passes[nextPass].image_draws) ++nextPass;
      const pass=passes[nextPass];
      if(!pass) { result.instrumentation_error="Submitted workspace product has no recorded draw"; return; }
      const fd=offers.get(product.publication);
      const observed={...product,fd_verified:!!fd && Object.entries(fd).every(([k,v])=>product[k]===v)};
      const draw=pass.products.length;
      pass.products.push(observed);
      physical.submitted?.(submitted,observed,nextPass,draw);
     }
    });
    restore.push(()=>watch(null));
   }
   /// Install a temporary method observer and register restoration of the previous descriptor.
   function hook(proto, name, observe) {
    const old = Object.getOwnPropertyDescriptor(proto, name);
    if (typeof old?.value !== "function") throw Error("Missing WebGPU observation: " + name);
    /// Call the original browser method and isolate observation errors from its return value.
    Object.defineProperty(proto, name, {...old, value: function(...args) {
     const value = Reflect.apply(old.value, this, args);
     try { observe(this, args, value); }
     catch (error) { result.instrumentation_error = String(error); }
     return value;
    }});
    restore.push(() => Object.defineProperty(proto, name, old));
   }
    const canvas = document.querySelector("canvas")?.getContext("webgpu");
    if (!canvas) throw Error("Iced WebGPU canvas unavailable");
    const contextProto = window.GPUCanvasContext.prototype;
    hook(contextProto, "getCurrentTexture", (context, _, texture) => {
     if (context !== canvas) return;
     awaitingMark = undefined;
     if (texture !== currentTexture) {
      currentTexture = texture;
      ++textureId;
     }
    });
    hook(window.GPUTexture.prototype, "createView", (texture, _, view) => {
     if (texture === currentTexture) views.set(view, {texture:textureId, view:++viewId});
    });
    hook(window.GPUDevice.prototype, "createCommandEncoder", (device, [desc], encoder) => {
     if (desc?.label !== "iced_wgpu encoder") return;
     const frame = {start:performance.now(), encoder:++encoderCount, pass_records:[], encode_ms:null,
      submission:null, canvas_texture_at_submit:null, canvas_mark:null};
     frames?.push(frame);
     encoders.set(encoder, frame);
    });
    hook(window.GPUCommandEncoder.prototype, "beginRenderPass", (encoder, [desc], pass) => {
     const frame = encoders.get(encoder);
     if (!frame) return;
     // The workspace fragment shader writes color location zero.
     const attachment = desc.colorAttachments[0];
     const resolve = views.get(attachment?.resolveTarget);
     const color = attachment?.storeOp === "store" && views.get(attachment.view);
     const canvas_target = resolve ? {...resolve, attachment:"resolve"} : color ? {...color, attachment:"color"} : null;
     const record = {label:desc.label ?? "", canvas_target, image_draws:0};
     if(physical) record.products=[];
     frame.pass_records.push(record);
     passes.set(pass, {record,workspace:false});
    });
    hook(window.GPURenderPassEncoder.prototype, "setPipeline", (pass, [pipeline]) => {
     const state = passes.get(pass);
     if (state) state.workspace = pipeline.label === "mmltk presentation pipeline";
    });
    hook(window.GPURenderPassEncoder.prototype, "draw", pass => {
     const state = passes.get(pass);
     if (state?.workspace) ++state.record.image_draws;
    });
    hook(window.GPUCommandEncoder.prototype, "finish", (encoder, _, buffer) => {
     const frame = encoders.get(encoder);
     if (frame) {
      frame.encode_ms = performance.now() - frame.start;
      buffers.set(buffer, frame);
     }
    });
    hook(window.GPUQueue.prototype, "submit", (_, [commands]) => {
     ++submission;
     for (const command of commands) {
      const frame = buffers.get(command);
      if (!frame) continue;
      frame.submission = submission;
      frame.submitted_at = performance.now();
      frame.canvas_texture_at_submit = textureId || null;
      if(physical) physical.canvas?.(frame);
     }
     // Renderer::present submits one command buffer, then marks synchronously.
     // An intervening submit or a later task cannot donate its mark.
     awaitingMark = commands.length === 1 ? buffers.get(commands[0]) : undefined;
     submitted=awaitingMark;
     nextPass=0;
     if (awaitingMark) queueMicrotask(() => { awaitingMark = undefined; submitted = undefined; });
    });
    if (typeof contextProto.markWorkspaceFrame === "function") hook(contextProto, "markWorkspaceFrame", (context, words) => {
     if (context === canvas && awaitingMark && words.length === 9) {awaitingMark.canvas_mark = Array.from(words);marked(awaitingMark);}
     awaitingMark = undefined;
    });
 }
