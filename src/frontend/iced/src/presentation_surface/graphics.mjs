// Configuration events come from the canvas owner after its actual WebGPU
// configure/unconfigure operation. No application record authorizes a binding.
let workspaceCanvas = null;
let workspacePeer = 0n, surface = 0;
let lastSession = 0n, lastRevision = 0n;
let received = null, departed = null;
let retainedProbe = null;
const part = n => Number(n & 0xffffffffn);
const join = (hi, lo) => (BigInt(hi) << 32n) | BigInt(lo);

function leave() {
    if (!lastSession) return;
    ++surface;
    retainedProbe?.finish(false);
    departed?.(workspacePeer, lastSession, lastRevision, surface);
    lastSession = lastRevision = 0n;
}
export function setWorkspacePeer(previous, next) {
    if ((previous && previous !== workspacePeer) || next === workspacePeer) return;
    leave();
    workspacePeer = next;
}
export function markWorkspaceFrame(session, revision) {
    if (!session || !revision) { leave(); return; }
    if (!workspaceCanvas || !workspacePeer || document.hidden) return;
    if (!lastSession || lastSession !== session) ++surface;
    lastSession = session;
    lastRevision = revision;
    workspaceCanvas.markWorkspaceFrame?.(part(workspacePeer >> 32n), part(workspacePeer),
        part(session >> 32n), part(session), part(revision >> 32n), part(revision), surface);
    retainedProbe?.submitted(workspacePeer, session, revision, surface);
}

export function bindWorkspaceReceipts(onPresentation, onDeparture) {
    received = onPresentation;
    departed = onDeparture;
    return () => {
        if (received !== onPresentation) return;
        setWorkspacePeer(workspacePeer, 0n);
        received = departed = null;
    };
}

export function bindWorkspace() {
    const feedback = (ph, pl, sh, sl, rh, rl, th, tl, ih, il, fh, fl, lh, ll, lifetime, quality) => {
        const peer = join(ph, pl), session = join(sh, sl), revision = join(rh, rl), stamp = join(th, tl);
        const matched = received?.(peer, session, revision, stamp, join(ih, il), join(fh, fl), join(lh, ll),
            (BigInt(lifetime) << 8n) | BigInt(quality));
        if (matched === true) retainedProbe?.presented(peer, session, revision, lifetime);
    };
    const visibility = () => { if (document.hidden) leave(); };
    document.addEventListener("visibilitychange", visibility);
    let registered = null;
    let stopped = false;
    let queued = false;
    let device = null;
    const retired = new WeakSet();
    const replace = next => {
        if (device === next) return;
        const previous = device;
        device = next;
        previous?.unbindWorkspace();
        if (!next) return;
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
    const discover = () => {
        queued = false;
        if (stopped) return;
        const devices = new Set();
        let context = null, canvasCount = 0;
        for (const canvas of document.querySelectorAll("canvas")) {
            let configured;
            try { context = canvas.getContext("webgpu"); configured = context?.getConfiguration?.()?.device; }
            catch { continue; }
            if (configured && !retired.has(configured)) { devices.add(configured); workspaceCanvas = context; ++canvasCount; }
        }
        if (canvasCount !== 1) workspaceCanvas = null;
        if (registered !== workspaceCanvas) {
            leave();
            registered?.setWorkspacePresentationCallback?.(null);
            registered = workspaceCanvas;
        }
        registered?.setWorkspacePresentationCallback?.(feedback);
        replace(devices.size === 1 ? devices.values().next().value : null);
    };
    const schedule = () => {
        if (!stopped && !queued) {
            queued = true;
            queueMicrotask(discover);
        }
    };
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
        leave();
        registered?.setWorkspacePresentationCallback?.(null);
        workspaceCanvas = null;
        lastSession = lastRevision = 0n;
        document.removeEventListener("visibilitychange", visibility);
        observer.disconnect();
        document.removeEventListener("mmltk-workspace-configuration", configuration, true);
        replace(null);
    };
}

// The packaged stopped-Live case arms this observer for one real control click.
// Neither a submission nor a physical callback dispatches an Iced event here.
export function settleRetainedWorkspace(expectedSession, completed) {
    retainedProbe?.finish(false);
    const expectedPeer = workspacePeer;
    let product = 0n, lifetime = 0, presented = false, quiet = 0;
    const deadline = setTimeout(() => probe.finish(false), 4000);
    const schedule = () => {
        clearTimeout(quiet);
        if (presented) quiet = setTimeout(() => probe.finish(true), 350);
    };
    const probe = {
        submitted(peer, session, revision, scope) {
            if (peer !== expectedPeer || session !== expectedSession || (product && (product !== revision || lifetime !== scope))) {
                probe.finish(false);
                return;
            }
            product = revision;
            lifetime = scope;
            schedule();
        },
        presented(peer, session, revision, scope) {
            if (!presented && product && peer === expectedPeer && session === expectedSession && revision === product && scope === lifetime) {
                presented = true;
                schedule();
            }
        },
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
