// Loaded only by an explicitly enabled packaged-browser inspection session.
// Application diagnostics live here; BrowserGlue only loads the selected module.
const MAX_COMMAND = 1 << 20;
const MAX_RESPONSE = 64 << 20;
const MAX_PIXELS = 16 * 1024 * 1024;
const ACTOR = "MmltkInspector";
let connectionSequence = 0;

class Connection {
  constructor(transport, window, retired) {
    this.transport = transport;
    this.window = window;
    this.retired = retired;
    this.identity = ++connectionSequence;
    this.closed = false;
    this.busy = false;
    this.header = "";
    this.remaining = null;
    this.chunks = [];
    this.output = "";
    this.offset = 0;
    this.stream = transport.openOutputStream(0, 0, 0).QueryInterface(Ci.nsIAsyncOutputStream);
    this.pump = Cc["@mozilla.org/network/input-stream-pump;1"].createInstance(Ci.nsIInputStreamPump);
    this.pump.init(transport.openInputStream(0, 0, 0), 0, 0, true);
    this.pump.asyncRead(this);
    this.send({mmltkInspectorProtocol: 1});
  }
  QueryInterface = ChromeUtils.generateQI(["nsIStreamListener", "nsIOutputStreamCallback"]);
  onStartRequest() {}
  onStopRequest() { this.close(); }
  onDataAvailable(request, stream, offset, count) {
    try {
      const reader = Cc["@mozilla.org/binaryinputstream;1"].createInstance(Ci.nsIBinaryInputStream);
      reader.setInputStream(stream);
      const bytes = reader.readBytes(count);
      let at = 0;
      while (at < bytes.length) {
        if (this.busy) throw new Error("Only one inspector command may be pending");
        if (this.remaining === null) {
          const c = bytes[at++];
          if (c !== ":") {
            if (!/[0-9]/.test(c) || this.header.length >= 7) throw new Error("Invalid packet length");
            this.header += c;
            continue;
          }
          this.remaining = Number(this.header);
          if (!this.header || this.remaining < 1 || this.remaining > MAX_COMMAND) throw new Error("Inspector command exceeds 1 MiB");
        }
        const end = Math.min(bytes.length, at + this.remaining);
        this.chunks.push(bytes.slice(at, end));
        this.remaining -= end - at;
        at = end;
        if (this.remaining === 0) {
          const payload = this.chunks.join("");
          this.chunks = [];
          this.header = "";
          this.remaining = null;
          const command = JSON.parse(new TextDecoder("utf-8", {fatal: true}).decode(Uint8Array.from(payload, c => c.charCodeAt(0))));
          this.busy = true;
          void this.execute(command);
        }
      }
    } catch (error) {
      dump(`GUI inspector connection: ${error}\n`);
      this.close();
    }
  }
  actor() {
    const browser = this.window.gBrowser.selectedBrowser;
    const uri = browser.currentURI;
    if (uri.host !== "127.0.0.1" || !new URL(uri.spec).searchParams.has("mmltk_inspect")) {
      throw new Error("The selected page is not an enabled application inspector");
    }
    return browser.browsingContext.currentWindowGlobal.getActor(ACTOR);
  }
  async execute(command) {
    let id = null;
    try {
      if (!Array.isArray(command) || command.length !== 4 || command[0] !== 0 || !Number.isSafeInteger(command[1])) throw new Error("Invalid inspector command");
      [, id] = command;
      const [, , method, params] = command;
      let result;
      if (method === "snapshot") {
        // The rect is always in CSS pixels. Native captures request the actual
        // compositor scale and never resize the resulting bitmap.
        const size = await this.actor().sendQuery("viewport", {devicePixels: params?.devicePixels === true});
        const scale = size.ratio ?? 1;
        if (Math.ceil(size.width * scale) * Math.ceil(size.height * scale) > MAX_PIXELS) throw new Error("Inspector viewport exceeds 16 megapixels");
        const rect = new this.window.DOMRect(0, 0, size.width, size.height);
        const image = await this.window.gBrowser.selectedBrowser.browsingContext.currentWindowGlobal.drawSnapshot(rect, scale, "rgb(0,0,0)");
        try {
          const canvas = this.window.document.createElementNS("http://www.w3.org/1999/xhtml", "canvas");
          canvas.width = image.width;
          canvas.height = image.height;
          canvas.getContext("2d").drawImage(image, 0, 0);
          result = canvas.toDataURL("image/png").split(",")[1];
          canvas.width = canvas.height = 0;
        } finally { image.close(); }
      } else if (method === "resize") {
        const {width, height} = params;
        if (![width, height].every(n => Number.isSafeInteger(n) && n > 0 && n <= 8192)
            || width * height > MAX_PIXELS) throw new Error("Invalid inspector viewport dimensions");
        const actor = this.actor();
        const before = await actor.sendQuery("viewport", {});
        if (width === before.width && height === before.height) {
          result = before;
        } else {
          // Request CSS content pixels while keeping the window manager's frame.
          this.window.resizeTo(this.window.outerWidth + width - before.width,
                               this.window.outerHeight + height - before.height);
          result = await actor.sendQuery("resizedViewport", before);
        }
      } else if (["script", "actions", "release"].includes(method)) {
        result = await this.actor().sendQuery(method, {...params, owner: this.identity});
        // Only a string crosses the actor boundary for script results.
        // Parse it before constructing the trusted socket envelope.
        if (method === "script") result = JSON.parse(result);
      } else throw new Error(`Unknown inspector command: ${method}`);
      this.send([1, id, null, result ?? null]);
    } catch (error) {
      this.send([1, id, {message: String(error)}, null]);
    } finally { this.busy = false; }
  }
  send(value) {
    if (this.closed) return;
    // ASCII JSON avoids splitting UTF-8 sequences on partial socket writes.
    const json = JSON.stringify(value).replace(/[\u007f-\uffff]/g, c => `\\u${c.charCodeAt(0).toString(16).padStart(4, "0")}`);
    if (json.length > MAX_RESPONSE || this.output) { this.close(); return; }
    this.output = `${json.length}:${json}`;
    this.offset = 0;
    this.stream.asyncWait(this, 0, 0, Services.tm.currentThread);
  }
  onOutputStreamReady() {
    if (this.closed) return;
    try {
      const chunk = this.output.slice(this.offset, this.offset + 65536);
      this.offset += this.stream.write(chunk, chunk.length);
      if (this.offset === this.output.length) this.output = "";
      else this.stream.asyncWait(this, 0, 0, Services.tm.currentThread);
    } catch (error) {
      if (error.result === Cr.NS_BASE_STREAM_WOULD_BLOCK) this.stream.asyncWait(this, 0, 0, Services.tm.currentThread);
      else this.close();
    }
  }
  close() {
    if (this.closed) return;
    this.closed = true;
    try { void this.actor().sendQuery("release", {owner: this.identity}).catch(() => {}); } catch {}
    this.pump.cancel(Cr.NS_BINDING_ABORTED);
    this.transport.close(Cr.NS_OK);
    this.output = "";
    this.chunks = [];
    this.retired(this);
  }
}

export function start(window) {
  const port = Number(Services.env.get("MMLTK_GUI_INSPECT_PORT"));
  if (!Number.isInteger(port) || port < 1 || port > 65535) throw new Error("Invalid inspector port");
  ChromeUtils.registerWindowActor(ACTOR, {
    child: {esModuleURI: "resource://mmltk-inspector/gui_inspector_actor.sys.mjs"},
    safeForUntrustedWebProcess: true,
    matches: ["http://127.0.0.1:*/*"], allFrames: false,
  });
  const socket = Cc["@mozilla.org/network/server-socket;1"].createInstance(Ci.nsIServerSocket);
  socket.init(port, true, -1);
  let active = null;
  const shutdown = () => {
    active?.close();
    socket.close();
    Services.obs.removeObserver(shutdown, "quit-application-granted");
    ChromeUtils.unregisterWindowActor(ACTOR);
  };
  Services.obs.addObserver(shutdown, "quit-application-granted");
  socket.asyncListen({
    onSocketAccepted(server, transport) {
      if (active) { transport.close(Cr.NS_ERROR_IN_PROGRESS); return; }
      try {
        active = new Connection(transport, window, retired => { if (active === retired) active = null; });
      } catch (error) {
        transport.close(Cr.NS_ERROR_FAILURE);
        dump(`GUI inspector connection setup: ${error}\n`);
      }
    },
    onStopListening() {},
  });
}
