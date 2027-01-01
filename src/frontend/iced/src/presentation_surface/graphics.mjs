// Configuration events come from the canvas owner after its actual WebGPU
// configure/unconfigure operation. No application record authorizes a binding.
/// Currently selected WebGPU canvas context, absent when discovery is ambiguous.
let workspaceCanvas = null;
/// Peer allowed to receive presentation feedback for the active workspace.
let workspacePeer = 0n;
/// Lifetime counter distinguishing successive canvas or session bindings.
let surface = 0;
/// Last session marked for presentation, zero after departure.
let lastSession = 0n;
/// Most recent revision marked in that session.
let lastRevision = 0n;
/// Callback receiving presentation feedback matched to the current peer.
let received = null;
/// Callback notified when a previously marked session leaves the workspace.
let departed = null;
/// Optional one-shot observer checking presentation of a retained workspace frame.
let retainedProbe = null;
/// Scoped inspector sink for peer changes and completed draw submissions.
let submissionObserver = null;
// This packaged-inspection hook only observes completed submissions and peer installation.
/// Notify an installed inspection hook without allowing observer failures to affect rendering.
function observe(name, ...args) {
    try { submissionObserver?.[name]?.(...args); } catch {}
}
/// Report the submitted product's identities and resource counts to the scoped inspector.
export function observedWorkspaceProduct(control, arenaHigh, arenaLow, slot, sourceHigh, sourceLow,
    kind, source, publication, run, sequence, imports, uniforms, groups, textures) {
    observe("product", {control, resources: {imports, uniforms, groups, textures}, arena: arenaHigh.toString(16).padStart(16, "0") + arenaLow.toString(16).padStart(16, "0"),
        slot, backing: sourceHigh.toString(16).padStart(16, "0") + sourceLow.toString(16).padStart(16, "0"),
        kind: String(kind), source: String(source), publication: String(publication), run: String(run), sequence: String(sequence)});
}
/// Extract the low 32 bits of a large identifier as a JavaScript number.
const part = n => Number(n & 0xffffffffn);
/// Reassemble a 64-bit identifier from high and low 32-bit words.
const join = (hi, lo) => (BigInt(hi) << 32n) | BigInt(lo);

/// Retire the marked session and notify departure once while advancing the surface lifetime.
function leave() {
    if (!lastSession) return;
    ++surface;
    retainedProbe?.finish(false);
    departed?.(workspacePeer, lastSession, lastRevision, surface);
    lastSession = lastRevision = 0n;
}
/// Replace the matching receipt peer without disturbing active canvas reads.
export function setWorkspaceReceiptPeer(previous, next) {
    if ((previous && previous !== workspacePeer) || next === workspacePeer) return;
    // Receipt delivery may disappear while this canvas and its GPU reads remain active.
    retainedProbe?.finish(false);
    workspacePeer = next;
    if (submissionObserver) observe("peer", String(next));
}
/// Mark a visible frame with peer, session, revision, publication and surface lifetime.
export function markWorkspaceFrame(session, revision, publication) {
    if (!session || !revision) { leave(); return; }
    if (!workspaceCanvas || document.hidden) return;
    if (!lastSession || lastSession !== session) ++surface;
    lastSession = session;
    lastRevision = revision;
    workspaceCanvas.markWorkspaceFrame?.(part(workspacePeer >> 32n), part(workspacePeer),
        part(session >> 32n), part(session), part(revision >> 32n), part(revision), part(publication >> 32n), part(publication), surface);
    if (!workspacePeer) return;
    retainedProbe?.submitted(workspacePeer, session, revision, surface);
}

/// Install presentation and departure callbacks and return a teardown scoped to that registration.
export function bindWorkspaceReceipts(onPresentation, onDeparture) {
    received = onPresentation;
    departed = onDeparture;
    return () => {
        if (received !== onPresentation) return;
        setWorkspaceReceiptPeer(workspacePeer, 0n);
        received = departed = null;
    };
}

/// Track configured canvases and device lifetime and return an idempotent cleanup function.
export function bindWorkspace(arm, onBinding) {
    /// Switch scoped submission observation and update diagnostic collection accordingly.
    const inspect = event => {
        submissionObserver = event.detail?.product ? event.detail : null;
        arm?.(!!submissionObserver);
        if (submissionObserver) observe("peer", String(workspacePeer));
    };
    document.addEventListener("mmltk-workspace-submission-observer", inspect);
    /// Reconstruct receipt identifiers and deliver feedback only for the current nonzero peer.
    const feedback = (ph, pl, sh, sl, rh, rl, uh, ul, th, tl, ih, il, fh, fl, lh, ll, lifetime, quality) => {
        const peer = join(ph, pl), session = join(sh, sl), revision = join(rh, rl), stamp = join(th, tl);
        if (!peer || peer !== workspacePeer) return;
        const matched = received?.(peer, session, revision, join(uh, ul), stamp, join(ih, il), join(fh, fl),
            [lifetime, quality, lh, ll]);
        if (matched === true) retainedProbe?.presented(peer, session, revision, lifetime);
    };
    /// Report workspace departure when the document becomes hidden.
    const visibility = () => { if (document.hidden) leave(); };
    document.addEventListener("visibilitychange", visibility);
    let registered = null;
    let stopped = false;
    let queued = false;
    let device = null;
    const retired = new WeakSet();
    let generation = 0n, bound = false;
    /// Apply trusted binding changes from the current device in generation order.
    const bindingEdge = event => {
        if (!event.isTrusted || event.currentTarget !== device) return;
        const [stamp, state] = event.detail.split(":");
        const next = BigInt(stamp), active = state === "1";
        if (next < generation || (next === generation && (!bound || active))) return;
        generation = next;
        bound = active;
        onBinding?.(active);
    };
    /// Unbind the previous device, attach the replacement and rediscover after device loss.
    const replace = next => {
        if (device === next) return;
        const previous = device;
        device = next;
        if (previous) {
            previous.removeEventListener("gpuexternaltexturebinding", bindingEdge);
            if (bound) onBinding?.(false);
            previous.unbindWorkspace();
        }
        generation = 0n;
        bound = false;
        if (!next) return;
        next.addEventListener("gpuexternaltexturebinding", bindingEdge);
        next.bindWorkspace();
        next.lost.then(() => {
            retired.add(next);
            if (!stopped && device === next) {
                leave();
                replace(null);
                schedule();
            }
        });
    };
    /// Move the presentation callback to a new canvas, ending any previously marked session.
    const selectCanvas = next => {
        if (registered !== next) {
            leave();
            registered?.setWorkspacePresentationCallback?.(null);
            registered = next;
        }
        workspaceCanvas = registered;
        registered?.setWorkspacePresentationCallback?.(feedback);
    };
    /// Select a unique configured canvas and device while skipping retired devices.
    const discover = () => {
        queued = false;
        if (stopped) return;
        const devices = new Set();
        let candidate = null, canvasCount = 0;
        for (const canvas of document.querySelectorAll("canvas")) {
            let context, configured;
            try { context = canvas.getContext("webgpu"); configured = context?.getConfiguration?.()?.device; }
            catch { continue; }
            if (configured && !retired.has(configured)) {
                devices.add(configured);
                candidate = context;
                ++canvasCount;
            }
        }
        selectCanvas(canvasCount === 1 ? candidate : null);
        replace(devices.size === 1 ? devices.values().next().value : null);
    };
    /// Coalesce canvas discovery into one pending microtask.
    const schedule = () => {
        if (!stopped && !queued) {
            queued = true;
            queueMicrotask(discover);
        }
    };
    /// Invalidate the registered presentation on trusted configuration changes and request discovery.
    const configuration = event => {
        if (!event.isTrusted) return;
        if (registered && event.target?.getContext?.("webgpu") === registered) leave();
        schedule();
    };
    document.addEventListener("mmltk-workspace-configuration", configuration, true);
    const observer = new MutationObserver(records => {
        if (records.some(record => [...record.addedNodes, ...record.removedNodes].some(node =>
            node.nodeName === "CANVAS" || node.querySelector?.("canvas")))) schedule();
    });
    observer.observe(document, { childList: true, subtree: true });
    schedule();
    return () => {
        if (stopped) return;
        stopped = true;
        document.removeEventListener("mmltk-workspace-submission-observer", inspect);
        submissionObserver = null;
        arm?.(false);
        selectCanvas(null);
        document.removeEventListener("visibilitychange", visibility);
        observer.disconnect();
        document.removeEventListener("mmltk-workspace-configuration", configuration, true);
        replace(null);
    };
}

/// Require presentation of one retained revision followed by 350 milliseconds without another
/// submission. Fail after four seconds. Observe the control click without synthesizing an Iced
/// event.
export function settleRetainedWorkspace(expectedSession, completed) {
    retainedProbe?.finish(false);
    const expectedPeer = workspacePeer;
    let product = 0n, lifetime = 0, presented = false, quiet = 0;
    const deadline = setTimeout(() => probe.finish(false), 4000);
    /// Restart the quiet interval once a matching presentation has occurred.
    const schedule = () => {
        clearTimeout(quiet);
        if (presented) quiet = setTimeout(() => probe.finish(true), 350);
    };
    const probe = {
        /// Remember the first product revision and fail the probe if revision, peer, session or surface
        /// lifetime changes.
        submitted(peer, session, revision, scope) {
            if (peer !== expectedPeer || session !== expectedSession || (product && (product !== revision || lifetime !== scope))) {
                probe.finish(false);
                return;
            }
            product = revision;
            lifetime = scope;
            schedule();
        },
        /// Start settling only after presentation matches the submitted product and scope.
        presented(peer, session, revision, scope) {
            if (!presented && product && peer === expectedPeer && session === expectedSession && revision === product && scope === lifetime) {
                presented = true;
                schedule();
            }
        },
        /// Disarm timers and report the observation result once for the current probe.
        finish(ok) {
            if (retainedProbe !== probe) return;
            retainedProbe = null;
            clearTimeout(deadline);
            clearTimeout(quiet);
            completed(ok ? "observed" : "failed");
        },
    };
    retainedProbe = probe;
}
