import test from "node:test";
import assert from "node:assert/strict";
import { bindWorkspace, bindWorkspaceReceipts, markWorkspaceFrame, setWorkspaceReceiptPeer } from "../src/presentation_surface/graphics.mjs";

function environment() {
    let configured = [];
    let queries = 0;
    const listeners = new Map();
    let mutation;
    let disconnected = false;
    globalThis.document = {
        querySelectorAll() {
            queries++;
            return configured.map(device => ({ getContext() { return { getConfiguration() { return { device }; } }; } }));
        },
        addEventListener(name, callback) { listeners.set(name, callback); },
        removeEventListener(name, callback) { assert.equal(listeners.get(name), callback); listeners.delete(name); },
    };
    globalThis.MutationObserver = class {
        constructor(callback) { mutation = callback; }
        observe() {}
        disconnect() { disconnected = true; }
    };
    const configure = (...devices) => {
        configured = devices;
        listeners.get("mmltk-workspace-configuration")?.({ isTrusted: true });
    };
    return {
        configure,
        added() { mutation([{ addedNodes: [{ nodeName: "CANVAS" }], removedNodes: [] }]); },
        queries() { return queries; },
        disposed() { assert.equal(listeners.size, 0); assert.equal(disconnected, true); },
        cleanup() { delete globalThis.document; delete globalThis.MutationObserver; },
    };
}

test("complete window departure, hidden document and replacement canvas require fresh Live proof", async () => {
    const env = environment();
    const d = device();
    let active, changed;
    const contexts = [];
    const nextCanvas = () => {
        const context = { getConfiguration: () => ({device: d}), setWorkspacePresentationCallback(cb) { this.feedback = cb; },
            markWorkspaceFrame(...args) { this.mark = args; } };
        contexts.push(context);
        return {getContext: () => context};
    };
    let canvas = nextCanvas();
    document.querySelectorAll = () => [canvas];
    const priorListener = document.addEventListener.bind(document);
    document.addEventListener = (name, cb, ...rest) => {
        if (name === "visibilitychange") changed = cb;
        return priorListener(name, cb, ...rest);
    };
    const leaves = [];
    const stop = bindWorkspace();
    const seen = [];
    const retire = bindWorkspaceReceipts((...args) => seen.push(args), (...args) => leaves.push(args));
    try {
        await flush();
        setWorkspaceReceiptPeer(0n, 0x20000000000001n);
        markWorkspaceFrame(9n, 30n, 0x20000000000002n);
        active = contexts[0].mark.at(-1);
        contexts[0].feedback(0x200000, 1, 0, 9, 0, 30, 0x200000, 2, 0, 91, 0, 2, 0, 92, 0, 93, active, 0);
        assert.deepEqual(seen, [[0x20000000000001n, 9n, 30n, 0x20000000000002n, 91n, 2n, 92n, [active, 0, 0, 93]]]);
        markWorkspaceFrame(0n, 0n, 0n);
        assert.equal(leaves.length, 1);
        assert.deepEqual(leaves[0].slice(0, 3), [0x20000000000001n, 9n, 30n]);
        markWorkspaceFrame(9n, 30n, 0x20000000000002n);
        assert.ok(contexts[0].mark.at(-1) > active);
        document.hidden = true;
        changed();
        assert.equal(leaves.length, 2);
        document.hidden = false;
        markWorkspaceFrame(9n, 30n, 0x20000000000002n);
        canvas = nextCanvas();
        env.configure(d);
        await flush();
        assert.equal(leaves.length, 3);
        markWorkspaceFrame(9n, 30n, 0x20000000000002n);
        assert.ok(contexts[1].mark.at(-1) > leaves[2][3]);
        const lifetime = contexts[1].mark.at(-1);
        setWorkspaceReceiptPeer(0x20000000000001n, 0n);
        markWorkspaceFrame(9n, 31n, 0x20000000000002n);
        assert.deepEqual(contexts[1].mark, [0, 0, 0, 9, 0, 31, 0x200000, 2, lifetime]);
        assert.equal(leaves.length, 3);
        assert.equal(d.unbinds, 0);
        const newer = [];
        const disconnect = bindWorkspaceReceipts((...args) => newer.push(args), () => {});
        retire();
        setWorkspaceReceiptPeer(0n, 13n);
        markWorkspaceFrame(9n, 30n, 0x20000000000002n);
        assert.equal(contexts[1].mark.at(-1), lifetime);
        contexts[1].feedback(0, 13, 0, 9, 0, 30, 0x200000, 2, 0, 96, 0, 4, 0, 97, 0, 97, contexts[1].mark.at(-1), 1);
        contexts[1].feedback(0, 12, 0, 9, 0, 30, 0, 99, 0, 96, 0, 4, 0, 97, 0, 97, lifetime, 1);
        assert.equal(newer.length, 1);
        assert.equal(seen.length, 1);
        disconnect();

    } finally { retire(); stop(); env.cleanup(); }
});

function device() {
    let lose, binding;
    const result = {
        addEventListener(name, callback) { assert.equal(name, "gpuexternaltexturebinding"); binding = callback; },
        removeEventListener(name, callback) { assert.equal(binding, callback); binding = undefined; },
        notify(generation, active) { binding?.({currentTarget: this, isTrusted: true, detail: generation + ":" + Number(active)}); },
        binds: 0, unbinds: 0,
        bindWorkspace() { this.binds++; },
        unbindWorkspace() { this.unbinds++; },
        lost: new Promise(resolve => { lose = resolve; }),
        lose() { lose(); },
    };
    return result;
}

const flush = async () => { await Promise.resolve(); await Promise.resolve(); };

test("live configuration replaces devices, ignores stale loss, and disposes exactly once", async () => {
    const env = environment();
    const a = device(), b = device();
    const changes = [];
    const stop = bindWorkspace(undefined, active => changes.push(active));
    try {
        await flush();
        env.configure(a);
        await flush();
        assert.equal(a.binds, 1);
        a.notify(1, true);
        setWorkspaceReceiptPeer(0n, 77n);
        setWorkspaceReceiptPeer(77n, 0n);
        assert.deepEqual(changes, [true]);
        env.configure(b); // No loss notification from A is needed.
        await flush();
        assert.equal(a.unbinds, 1);
        assert.equal(b.binds, 1);
        b.notify(2, true);
        b.notify(1, false);
        a.notify(1, false);
        a.lose();
        await flush();
        assert.equal(b.unbinds, 0);
        assert.deepEqual(changes, [true, false, true]);
        env.configure(b);
        await flush();
        assert.equal(b.binds, 1);
        b.lose();
        await flush();
        assert.deepEqual(changes, [true, false, true, false]);
        stop(); stop();
        assert.equal(a.unbinds, 1);
        assert.equal(b.unbinds, 1);
        env.disposed();
    } finally { stop(); env.cleanup(); }
});

test("ambiguity and unconfigured canvases wait for events without polling", async () => {
    const env = environment();
    const a = device(), b = device();
    const stop = bindWorkspace();
    try {
        env.configure(a, b);
        await flush();
        const queries = env.queries();
        await flush();
        assert.equal(env.queries(), queries);
        assert.equal(a.binds + b.binds, 0);
        env.configure(a);
        env.added();
        await flush();
        assert.equal(a.binds, 1);
        a.lose();
        await flush();
        assert.equal(a.unbinds, 1);
        env.configure(b);
        await flush();
        assert.equal(b.binds, 1);
    } finally { stop(); env.cleanup(); }
});

test("canvas callbacks follow rediscovery while loss and disposal leave one device owner", async () => {
    const env = environment();
    const a = device(), b = device(), callbacks = [];
    let active = a;
    const context = {
        getConfiguration: () => ({device: active}),
        setWorkspacePresentationCallback: callback => callbacks.push(callback),
    };
    const canvas = {getContext: () => context};
    let canvases = [canvas];
    document.querySelectorAll = () => canvases;
    const dispose = bindWorkspace();
    try {
        await flush();
        const first = callbacks.at(-1);
        assert.equal(typeof first, "function");
        env.added();
        await flush();
        assert.deepEqual(callbacks, [first, first]);
        canvases = [canvas, {getContext: () => ({getConfiguration: () => ({device: active})})}];
        env.added();
        await flush();
        assert.equal(callbacks.at(-1), null);
        assert.deepEqual([a.binds, a.unbinds], [1, 0]);
        canvases = [canvas];
        a.lose();
        active = b;
        env.configure(b);
        await flush();
        assert.deepEqual([a.unbinds, b.binds], [1, 1]);
        assert.equal(callbacks.at(-1), first);
        env.added();
        dispose();
        await flush();
        assert.equal(callbacks.at(-1), null);
        assert.deepEqual([b.binds, b.unbinds], [1, 1]);
        env.disposed();
    } finally { dispose(); env.cleanup(); }
});

test("stop during initial discovery cancels binding and removes all observers", async () => {
    const env = environment();
    const a = device();
    const stop = bindWorkspace();
    env.configure(a);
    stop();
    try {
        await flush();
        assert.equal(a.binds, 0);
        assert.equal(env.queries(), 0);
        env.disposed();
    } finally { env.cleanup(); }
});
