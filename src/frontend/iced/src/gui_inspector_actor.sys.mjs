// Privileged input stays confined to the explicitly enabled application page.
// Geometry and widget state come from its ordinary Iced operation bridge.
/// Content actor for local inspection of the explicitly enabled application window.
export class MmltkInspectorChild extends JSWindowActorChild {
  /// Connection identity responsible for currently held input.
  owner = null;
  /// Last pointer location and held mouse button mask.
  pointer = {x: 0, y: 0, buttons: 0};
  /// Keys currently held by the inspection client.
  keys = new Set();
  /// Text input processor retained for keyboard event delivery.
  tip = null;

  /// Dispatch inspection requests and reject action batches exceeding eight sources or 10,000 actions
  /// per source.
  async receiveMessage({name, data}) {
    if (name === "viewport") return data.devicePixels ? {...this.viewport(), ratio: this.contentWindow.devicePixelRatio} : this.viewport();
    if (name === "resizedViewport") return this.resizedViewport(data);
    if (name === "release") {
      if (data.owner === this.owner) this.release();
      return null;
    }
    if (name === "script") return this.script(data);
    if (name !== "actions") throw new Error(`Unknown inspector actor command: ${name}`);
    if (this.owner !== data.owner) { this.release(); this.owner = data.owner; }
    const sources = data.actions;
    if (!Array.isArray(sources) || sources.length > 8 || sources.some(s => !Array.isArray(s.actions) || s.actions.length > 10000)) throw new Error("Invalid input action sequences");
    if (data.verifyWheel === undefined) return this.runActions(sources, data.owner);
    if (typeof data.verifyWheel !== "boolean") throw new Error("Expected a wheel modifier state");
    const win = this.contentWindow;
    /// Snapshot viewport dimensions and zoom before checking a modified wheel event.
    const scale = () => [win.innerWidth, win.innerHeight, win.devicePixelRatio, win.visualViewport.scale];
    const before = scale();
    let observed = 0, matches = true;
    /// Count wheel events and check their trusted origin and expected control modifier.
    const wheel = event => { ++observed; matches &&= event.isTrusted && event.ctrlKey === data.verifyWheel; };
    win.addEventListener("wheel", wheel, {capture:true, passive:true});
    try {
      await this.runActions(sources, data.owner);
      if (observed !== 1 || !matches) throw new Error("Trusted wheel or held Ctrl state did not match");
      if (!scale().every((value, index) => value === before[index])) throw new Error("Wheel changed browser scale");
      return null;
    } finally {
      win.removeEventListener("wheel", wheel, true);
    }
  }
  /// Run synchronized input ticks for the current owner using the longest requested delay per tick,
  /// up to 1,000 milliseconds.
  async runActions(sources, owner) {
    const length = Math.max(0, ...sources.map(s => s.actions.length));
    for (let tick = 0; tick < length; ++tick) {
      if (this.owner !== owner) throw new Error("Inspector input was released");
      let duration = 0;
      for (const source of sources) {
        const action = source.actions[tick];
        if (!action) continue;
        if (!Number.isFinite(action.duration ?? 0) || (action.duration ?? 0) < 0 || (action.duration ?? 0) > 1000) throw new Error("Action duration must be 0–1000 ms");
        duration = Math.max(duration, action.duration ?? 0);
        if (action.type === "pause") continue;
        if (source.type === "pointer") this.pointerAction(action);
        else if (source.type === "key") this.keyAction(action);
        else if (source.type === "wheel" && action.type === "scroll") {
          const {x, y} = this.position(action);
          if (![action.deltaX, action.deltaY].every(Number.isFinite)) throw new Error("Wheel deltas must be finite");
          this.contentWindow.windowUtils.sendWheelEvent(x, y, action.deltaX, action.deltaY, 0, 0, this.modifiers(), 0, 0, 0);
        } else throw new Error(`Unsupported input source: ${source.type}`);
      }
      // Explicit action durations and render handoffs only; no polling loop.
      if (duration) await new Promise(resolve => this.contentWindow.setTimeout(resolve, duration));
      await this.painted();
    }
    return null;
  }
  /// Measure current content width and height in CSS pixels.
  viewport() {
    return {width: this.contentWindow.innerWidth, height: this.contentWindow.innerHeight};
  }
  /// Wait for a resize or clamping deadline and return the observed viewport after rendering.
  async resizedViewport(before) {
    const win = this.contentWindow;
    let timer, resized, paintTimeout;
    try {
      // An already-clamped window may receive no resize event. In that case
      // measure its actual content extent after the compositor response window.
      if (win.innerWidth === before.width && win.innerHeight === before.height) {
        await new Promise(resolve => {
          resized = resolve;
          win.addEventListener("resize", resized, {once: true});
          timer = win.setTimeout(resolve, 1500);
        });
      }
      await Promise.race([this.painted(), new Promise((_, reject) => {
        paintTimeout = win.setTimeout(() => reject(new Error("Inspector resize render timed out")), 3000);
      })]);
      return this.viewport();
    } finally {
      if (resized) win.removeEventListener("resize", resized);
      win.clearTimeout(timer);
      win.clearTimeout(paintTimeout);
    }
  }
  /// Resolve after two successive animation frame callbacks.
  painted() {
    return new Promise(resolve => this.contentWindow.requestAnimationFrame(() => this.contentWindow.requestAnimationFrame(resolve)));
  }
  /// Resolve finite viewport coordinates from a viewport or pointer-relative action.
  position(action) {
    if (action.origin && action.origin !== "viewport" && action.origin !== "pointer") throw new Error("Input origin must be viewport or pointer");
    const x = action.x + (action.origin === "pointer" ? this.pointer.x : 0);
    const y = action.y + (action.origin === "pointer" ? this.pointer.y : 0);
    if (![x, y].every(Number.isFinite)) throw new Error("Input coordinates must be finite");
    return {x, y};
  }
  /// Update pointer state and deliver a supported mouse action.
  pointerAction(action) {
    const win = this.contentWindow;
    const position = action.type === "pointerMove" ? this.position(action) : this.pointer;
    const target = win.document.elementFromPoint(position.x, position.y);
    if (!target) throw new Error("Pointer is outside the application viewport");
    let type;
    let button = 0;
    if (action.type === "pointerMove") { Object.assign(this.pointer, position); type = "mousemove"; }
    else {
      button = action.button;
      if (!Number.isInteger(button) || button < 0 || button > 2) throw new Error("Mouse button must be 0, 1 or 2");
      const bit = [1, 4, 2][button];
      if (action.type === "pointerDown") { this.pointer.buttons |= bit; type = "mousedown"; }
      else if (action.type === "pointerUp") { this.pointer.buttons &= ~bit; type = "mouseup"; }
      else throw new Error(`Unsupported pointer action: ${action.type}`);
    }
    const utils = win.windowUtils;
    // Use Gecko's EventUtils path: it supplies real pointer coalescing, focus,
    // hit testing and capture. A constructed PointerEvent has no coalesced
    // movement samples, which makes Winit discard its cursor movement.
    win.synthesizeMouseEvent(type, this.pointer.x, this.pointer.y, {
      identifier: utils.DEFAULT_MOUSE_POINTER_ID, button, buttons: this.pointer.buttons, modifiers: this.modifiers(),
    }, {toWindow: true});
  }
  /// Derive the event modifier flags from the currently held keys.
  modifiers() {
    const utils = this.contentWindow.windowUtils;
    return (this.keys.has("\uE009") ? utils.MODIFIER_CONTROL : 0)
      | (this.keys.has("\uE008") ? utils.MODIFIER_SHIFT : 0)
      | (this.keys.has("\uE00A") ? utils.MODIFIER_ALT : 0)
      | (this.keys.has("\uE03D") ? utils.MODIFIER_META : 0);
  }
  /// Apply a keyboard transition through the window's text input processor.
  keyAction(action) {
    const win = this.contentWindow;
    if (!this.tip) {
      this.tip = Cc["@mozilla.org/text-input-processor;1"].createInstance(Ci.nsITextInputProcessor);
      if (!this.tip.beginInputTransactionForTests(win)) { this.tip = null; throw new Error("Keyboard input is unavailable"); }
    }
    const special = {"\uE003": "Backspace", "\uE004": "Tab", "\uE006": "Enter", "\uE007": "Enter",
      "\uE008": "Shift", "\uE009": "Control", "\uE00A": "Alt", "\uE00C": "Escape", "\uE017": "Delete",
      "\uE012": "ArrowLeft", "\uE013": "ArrowUp", "\uE014": "ArrowRight", "\uE015": "ArrowDown", "\uE03D": "Meta"};
    if (typeof action.value !== "string" || [...action.value].length !== 1) throw new Error("Key value must be one Unicode character or supported special key");
    const key = special[action.value] ?? action.value;
    const keyCode = key === " " ? 32 : /^[a-z0-9]$/i.test(key) ? key.toUpperCase().charCodeAt(0) : 0;
    const event = new win.KeyboardEvent("", {key, keyCode});
    const flags = special[action.value] ? Ci.nsITextInputProcessor.KEY_NON_PRINTABLE_KEY : keyCode ? 0 : Ci.nsITextInputProcessor.KEY_KEEP_KEYCODE_ZERO;
    if (action.type === "keyDown") { this.keys.add(action.value); this.tip.keydown(event, flags); }
    else if (action.type === "keyUp") { this.tip.keyup(event, flags); this.keys.delete(action.value); }
    else throw new Error(`Unsupported key action: ${action.type}`);
  }
  /// Release held keys and buttons and clear the current input owner.
  release() {
    for (const value of [...this.keys]) this.keyAction({type: "keyUp", value});
    for (let button = 0; button < 3; ++button) {
      if (this.pointer.buttons & [1, 4, 2][button]) this.pointerAction({type: "pointerUp", button});
    }
    this.tip = null;
    this.owner = null;
  }
  /// Run a local inspection callback with a ten-second deadline and serialize its result in the page
  /// realm.
  async script({script, args, async}) {
    if (typeof script !== "string" || !Array.isArray(args)) throw new Error("Invalid inspector script");
    const sandbox = Cu.waiveXrays(Cu.Sandbox(this.contentWindow, {
      sandboxPrototype: this.contentWindow, sameZoneAs: this.contentWindow,
      wantComponents: false, wantXrays: false,
    }));
    let timeout;
    try {
      // Build the argument list inside its own compartment, as Gecko's script
      // evaluator does. Mutating a content Array through an Xray wrapper can
      // otherwise hide the appended callback from the evaluated function.
      sandbox.inspectorArguments = Cu.cloneInto(args, sandbox);
      const body = `(function(){${script}\n}).apply(null, inspectorArguments)`;
      const operation = new Promise((resolve, reject) => {
        sandbox.inspectorComplete = Cu.exportFunction(resolve, sandbox);
        try {
          const value = Cu.evalInSandbox((async ? "inspectorArguments.push(value => inspectorComplete(value));" : "") + body, sandbox);
          if (!async) resolve(value);
        } catch (error) { reject(error); }
      });
      const result = await Promise.race([operation, new Promise((resolve, reject) => {
        timeout = this.contentWindow.setTimeout(() => reject(new Error("Inspector script timed out")), 10000);
      })]);
      // Traverse page-owned layout trees in their own realm. Walking them
      // from the actor creates wrappers for each node, rectangle and array
      // that can survive the request and stall later frames during GC.
      if (result === undefined) return "null";
      const encode = Cu.evalInSandbox("value => window.JSON.stringify(value)", sandbox);
      const json = encode(Cu.waiveXrays(result));
      if (typeof json !== "string") throw new Error("Inspector script did not return JSON");
      return json;
    } finally {
      this.contentWindow.clearTimeout(timeout);
      Cu.nukeSandbox(sandbox);
    }
  }
  /// Drop retained keyboard state when the window actor is destroyed.
  didDestroy() {
    this.keys.clear();
    this.tip = null;
  }
}
