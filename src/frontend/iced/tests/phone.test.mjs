import assert from "node:assert/strict";
import {readFileSync} from "node:fs";
import {test} from "node:test";
import {runInNewContext} from "node:vm";

const page = readFileSync(new URL("../../../backend/media/phone/src/phone.html", import.meta.url), "utf8");
const script = page.match(/<script>([\s\S]*?)<\/script>/)[1];

function assertRetired(...peers) {
    for (const peer of peers) {
        assert.equal(peer.closes, 1);
        assert.equal(peer.track.stops, 1);
    }
}

function phone(hash = "#01234567", reject = false, storage = new Map()) {
    const controls = {
        code: { value: "" }, pair: {}, status: {}, toggle: {}, camera: {value: "environment"},
        quality: {value: "auto", options: [{}], add(item) { this.options.push(item); }},
        preview: {videoWidth: 1280, videoHeight: 720, async play() {},
            requestVideoFrameCallback(fn) { calls.draw = fn; return 7; },
            cancelVideoFrameCallback(ticket) { calls.cancelled = ticket; },
            getVideoPlaybackQuality() { return {totalVideoFrames: calls.previewFrames}; },
        },
    };
    const events = {};
    const calls = {peers: [], cameras: [], crops: [], timers: new Map(), reject};
    const mediaTrack = () => ({stops: 0, stop() { this.stops++; }});
    const track = {
        getCapabilities: () => ({frameRate: {max: 60}, width: {max: 1920}, height: {max: 1080}}),
        async applyConstraints(c) { calls.constraints = c; },
        getSettings: () => ({width: 1280, height: 720, frameRate: 60}),
    };
    class Peer {
        constructor(options) {
            this.closes = 0;
            this.connectionState = "connected";
            calls.servers = options.iceServers;
            calls.pc = this;
            calls.peers.push(this);
        }
        createDataChannel(label) { return calls.channel = this.channel = {label}; }
        async getStats() { return [calls.stats]; }
        addTransceiver(outbound, options) {
            this.track = outbound;
            calls.direction = options.direction;
            calls.cropped = !calls.cameras.includes(outbound);
            return {sender: {
                getParameters: () => ({encodings: [{}]}),
                async setParameters(p) { calls.encoding = p.encodings[0]; calls.preference = p.degradationPreference; }
            }};
        }
        async createOffer() { return {sdp: "offer"}; }
        async setLocalDescription(value) { this.localDescription = value; }
        async setRemoteDescription(value) { calls.answer = value; }
        close() {
            this.closes++;
            this.connectionState = "closed";
            this.onconnectionstatechange?.();
        }
    }
    const listen = (id, callback) => { events[id] = callback; };
    const document = {getElementById: id => controls[id], addEventListener: listen,
        createElement(kind) {
            assert.equal(kind, "canvas");
            return calls.canvas = {
                getContext: () => ({drawImage(_, ...coords) {
                    if (calls.drawError) throw calls.drawError;
                    calls.coords = coords;
                }}),
                captureStream() {
                    const crop = mediaTrack();
                    calls.crops.push(crop);
                    return {getVideoTracks: () => [crop]};
                },
            };
        },
    };
    runInNewContext(script, {
        window: {RTCPeerConnection: Peer}, document, location: {hash}, addEventListener: listen,
        sessionStorage: {getItem: key => storage.get(key), setItem: (key,value) => storage.set(key,value)},
        setTimeout(fn, delay) {
            const key = delay === 8000 ? "deadline" : "retry";
            const timer = () => {
                calls.timers.delete(timer);
                if (calls[key] === timer) calls[key] = null;
                return fn();
            };
            calls.timers.set(timer, delay);
            return calls[key] = timer;
        },
        clearTimeout(timer) {
            calls.timers.delete(timer);
            if (calls.retry === timer) calls.retry = null;
            if (calls.deadline === timer) calls.deadline = null;
        },
        Option: class {}, AbortController, RTCPeerConnection: Peer, performance,
        clearInterval(fn) { if (calls.tick === fn) calls.tick = null; },
        setInterval(fn) { return calls.tick = fn; },
        crypto: { randomUUID: () => "00112233-4455-6677-8899-aabbccddeeff" },
        navigator: {mediaDevices: {async getUserMedia(opts) {
            calls.camera = opts;
            const camera = {...mediaTrack(), ...track};
            calls.cameras.push(camera);
            if (calls.permission) await calls.permission;
            return {getTracks: () => [camera], getVideoTracks: () => [camera]};
        }}},
        async fetch(url, options) {
            calls.offer = {url, ...options};
            if (calls.offline) throw TypeError("network unavailable");
            if (calls.pendingAnswer) return calls.pendingAnswer;
            return {ok: !calls.reject, status: calls.reject ? 403 : 200, text: async () => calls.reject ? "Check code" : "answer"};
        },
    });
    return {controls, events, calls, document};
}

test("phone QR starts a silent send-only camera and stops on lock", async () => {
    const {controls, calls, document, events} = phone();
    assert.equal(controls.pair.hidden, true);
    assert.equal(calls.camera, undefined);
    await controls.toggle.onclick();
    assert.equal(calls.camera.audio, false);
    assert.equal(calls.constraints.width.exact, 1280);
    assert.equal(calls.constraints.frameRate.ideal, 60);
    assert.equal(calls.servers.length, 0);
    assert.equal(calls.direction, "sendonly");
    assert.equal(calls.offer.url, "/phone/offer");
    assert.equal(calls.offer.headers["X-Pairing-Code"], "01234567");
    assert.equal(calls.answer.sdp, "answer");
    assert.equal(calls.preference, "maintain-framerate");
    assert.equal(calls.encoding.maxFramerate, 60);
    assert.equal(calls.offer.headers["X-Camera-View"], "1280,720,0,0,0,0");
    assert.equal(controls.quality.options[5].disabled, true);
    document.hidden = true;
    events.visibilitychange();
    assertRetired(calls.pc);
    assert.equal(controls.preview.srcObject, null);
    assert.equal(controls.toggle.textContent, "Start camera");
});

test("phone manual entry and pairing errors release the camera", async () => {
    const {controls, calls} = phone("", true);
    await controls.toggle.onclick();
    assert.equal(calls.camera, undefined);
    controls.code.value = "00000001";
    controls.quality.value = "1";
    await controls.toggle.onclick();
    assert.equal(calls.constraints.width.exact, 1920);
    assert.equal(controls.pair.hidden, false);
    assert.equal(controls.code.disabled, false);
    assert.equal(controls.code.value, "");
    assert.equal(controls.status.textContent, "Check code");
    assertRetired(calls.pc);
});

test("phone applies the Live crop before encoding and restores the camera for editing", async () => {
    const {controls, calls} = phone();
    await controls.toggle.onclick();
    const budget = calls.encoding.maxBitrate;
    const session = calls.offer.headers["X-Phone-Session"];
    assert.equal(calls.cropped, false);
    assert.equal(calls.channel.label, "live-crop");
    const camera = calls.cameras[0];
    const full = calls.pc;
    assert.equal(full.track, camera);
    const first = calls.channel;
    await first.onmessage({data: "[640,360,40,20,201,101]"});
    assert.equal(calls.cropped, true);
    assert.deepEqual(calls.coords, [80,40,402,202,0,0,202,102]);
    assert.equal(calls.offer.headers["X-Camera-View"], "640,360,40,20,201,101");
    assert.equal(calls.offer.headers["X-Phone-Session"], session);
    assert.ok(calls.encoding.maxBitrate < budget);
    const crop = calls.pc;
    assert.equal(full.closes, 1);
    assert.equal(camera.stops, 0);
    await calls.channel.onmessage({data: "[640,360,200,100,201,101]"});
    assert.deepEqual(calls.coords, [400,200,402,202,0,0,202,102]);
    const pan = calls.pc;
    assertRetired(crop);
    assert.equal(pan.track.stops, 0);
    await first.onmessage({data: "[0,0,0,0,0,0]"});
    assert.equal(calls.pc, pan);
    assert.equal(calls.cropped, true);
    await calls.channel.onmessage({data: "[0,0,0,0,0,0]"});
    assert.equal(calls.offer.headers["X-Camera-View"], "1280,720,0,0,0,0");
    assert.equal(calls.cropped, false);
    assert.equal(calls.encoding.maxBitrate, budget);
    assertRetired(pan);
    assert.equal(calls.pc.track, camera);
    assert.equal(calls.cancelled, 7);
    assert.equal(camera.stops, 0);
    controls.toggle.onclick();
    assertRetired(calls.pc);
});

test("phone releases late permission without disturbing the new camera", async () => {
    const {controls, calls} = phone();
    let allow;
    calls.permission = new Promise(resolve => { allow = resolve; });
    const opening = controls.toggle.onclick();
    const first = calls.cameras[0];
    controls.toggle.onclick();
    assert.equal(controls.status.textContent, "Camera stopped.");
    calls.permission = null;
    await controls.toggle.onclick();
    const current = controls.preview.srcObject;
    allow();
    await opening;
    assert.equal(first.stops, 1);
    assert.equal(calls.peers.length, 1);
    assert.equal(controls.preview.srcObject, current);
    assert.equal(calls.pc.track, calls.cameras[1]);
    assert.equal(calls.pc.track.stops, 0);
    assert.equal(calls.pc.closes, 0);
    controls.toggle.onclick();
});

const selection = {data: "[1280,720,20,10,640,320]"};
const pan = {data: "[1280,720,120,60,640,320]"};

test("phone stops both crop owners while a pending offer finishes after a restart", async () => {
    const {controls, calls} = phone();
    await controls.toggle.onclick();
    await calls.channel.onmessage(selection);
    const previous = calls.pc;
    let respond;
    calls.pendingAnswer = new Promise(resolve => { respond = resolve; });
    const replacing = previous.channel.onmessage(pan);
    await new Promise(resolve => setImmediate(resolve));
    const pending = calls.pc;
    const {signal} = calls.offer;
    assert.equal(calls.offer.headers["X-Camera-View"], "1280,720,120,60,640,320");
    assert.equal(previous.closes, 0);
    assert.equal(previous.track.stops, 0);
    assert.equal(pending.track.stops, 0);
    await previous.channel.onmessage(selection);
    assert.equal(calls.peers.length, 3);
    assert.equal(calls.timers.get(calls.deadline), 8000);
    controls.toggle.onclick();
    assert.ok(signal.aborted);
    assert.equal(calls.timers.size, 0);
    assert.equal(calls.tick, null);
    assert.equal(controls.preview.srcObject, null);
    assert.equal(calls.cameras[0].stops, 1);
    calls.pendingAnswer = null;
    await controls.toggle.onclick();
    const current = calls.pc;
    respond({ok: false, status: 403, text: async () => "Expired offer"});
    await replacing;
    assertRetired(previous, pending);
    assert.equal(current.closes, 0);
    assert.equal(current.track, calls.cameras[1]);
    assert.equal(current.track.stops, 0);
    assert.equal(controls.code.value, "01234567");
    assert.equal(controls.status.textContent, "Connecting to Live…");
    assert.equal(calls.timers.size, 0);
    controls.toggle.onclick();
});

test("phone applies delayed reports only while the reporting peer is still committed", async () => {
    for (const timing of ["offering", "replaced", "hidden"]) {
        const {controls, calls, events} = phone();
        await controls.toggle.onclick();
        await calls.channel.onmessage(selection);
        const previous = calls.pc;
        const resized = controls.preview.onresize;
        let respond, deliver;
        previous.getStats = () => new Promise(resolve => { deliver = resolve; });
        const reporting = calls.tick();
        calls.pendingAnswer = new Promise(resolve => { respond = resolve; });
        const replacing = previous.channel.onmessage(pan);
        const current = calls.pc;
        const finish = () => deliver([{type:"outbound-rtp", framesSent:1, frameWidth:640, frameHeight:320}]);
        previous.connectionState = "disconnected";
        previous.onconnectionstatechange();
        assert.equal(previous.closes, 0);
        if (timing === "offering") {
            finish();
            await reporting;
            assert.equal(controls.status.textContent, "Live · 640 × 320");
        }
        respond({ok: true, text: async () => "answer"});
        await replacing;
        assertRetired(previous);
        assert.equal(current.track.stops, 0);
        assert.equal(calls.cameras[0].stops, 0);
        if (timing === "hidden") events.pagehide();
        const status = controls.status.textContent;
        previous.onconnectionstatechange();
        await previous.channel.onmessage(selection);
        controls.preview.videoWidth = 720;
        controls.preview.videoHeight = 1280;
        await resized();
        if (timing !== "offering") {
            finish();
            await reporting;
        }
        assert.equal(controls.status.textContent, status);
        assert.equal(calls.peers.length, 3);
        assert.equal(calls.timers.size, 0);
        if (timing !== "hidden") {
            calls.stats = {type:"outbound-rtp", framesSent:1, frameWidth:320, frameHeight:160};
            await calls.tick();
            assert.equal(controls.status.textContent, "Live · 320 × 160");
            controls.toggle.onclick();
        }
        assertRetired(previous, current);
        assert.equal(calls.cameras[0].stops, 1);
    }
});

test("phone keeps camera ownership through a failed replacement and retries only transient failures", async () => {
    for (const permanent of [false, true]) {
        const {controls, calls} = phone();
        await controls.toggle.onclick();
        const camera = calls.pc.track;
        await calls.channel.onmessage(selection);
        const previous = calls.pc;
        calls.reject = permanent;
        calls.offline = !permanent;
        await previous.channel.onmessage(pan);
        const rejected = calls.pc;
        assert.notEqual(rejected, previous);
        assertRetired(previous, rejected);
        if (permanent) {
            assert.equal(calls.timers.size, 0);
            assert.equal(camera.stops, 1);
            assert.equal(controls.code.value, "");
            assert.equal(controls.status.textContent, "Check code");
            assert.equal(controls.toggle.textContent, "Start camera");
        } else {
            assert.equal(calls.timers.size, 1);
            assert.equal(calls.timers.get(calls.retry), 700);
            assert.equal(camera.stops, 0);
            assert.equal(controls.status.textContent, "Reconnecting to Live…");
            calls.offline = false;
            await calls.retry();
            assert.equal(calls.timers.size, 0);
            assert.equal(calls.pc.track, camera);
            assert.equal(calls.cameras.length, 1);
            controls.toggle.onclick();
            assert.equal(camera.stops, 1);
        }
    }
});

test("phone releases a canvas track when its initial draw fails", async () => {
    const {controls, calls} = phone();
    await controls.toggle.onclick();
    const full = calls.pc;
    calls.drawError = Error("Cannot draw the camera");
    await calls.channel.onmessage(selection);
    assert.equal(calls.crops[0].stops, 1);
    assert.equal(calls.pc.closes, 1);
    assertRetired(full);
    assert.equal(calls.timers.size, 0);
    assert.equal(controls.status.textContent, calls.drawError.message);
});

test("phone rotation returns to full capture and ignores crops from the previous orientation", async () => {
    const {controls, calls} = phone();
    await controls.toggle.onclick();
    await calls.channel.onmessage(selection);
    assert.equal(calls.cropped, true);
    const preview = controls.preview;
    preview.videoWidth = 720;
    preview.videoHeight = 1280;
    await preview.onresize();
    assert.equal(calls.cropped, false);
    assert.equal(calls.crops[0].stops, 1);
    assert.equal(calls.offer.headers["X-Camera-View"], "720,1280,0,0,0,0");
    await calls.channel.onmessage(selection);
    assert.equal(calls.cropped, false);
    await calls.channel.onmessage({data: "[720,1280,50,6,300,510]"});
    assert.deepEqual(calls.coords, [50,6,300,510,0,0,300,510]);
    controls.toggle.onclick();
});

test("phone separates camera cadence, outbound frames and wire bitrate", async () => {
    const {controls, calls} = phone();
    await controls.toggle.onclick();
    calls.stats = {type:"outbound-rtp", timestamp:1000, framesSent:11, bytesSent:1000};
    calls.previewFrames = 60;
    await calls.tick();
    calls.stats = {type:"outbound-rtp", timestamp:2000, framesSent:31, bytesSent:251000, qualityLimitationReason:"bandwidth"};
    calls.previewFrames = 120;
    await calls.tick();
    assert.match(controls.status.textContent, /Camera 60 fps · Sent 20 fps · 2.00 Mbps · Limited by bandwidth/);
});

test("phone resumes a paired tab after app restart, lock and reload until stopped", async () => {
    const storage = new Map();
    const {controls, calls, events, document} = phone("#12345678", false, storage);
    await controls.toggle.onclick();
    const id = calls.offer.headers["X-Phone-Session"];
    calls.pc.connectionState = "disconnected";
    calls.pc.onconnectionstatechange();
    assert.match(controls.status.textContent, /Reconnecting/);
    calls.offline = true;
    await calls.retry();
    calls.offline = false;
    await calls.retry();
    assert.equal(calls.offer.headers["X-Phone-Session"], id);
    assert.equal(calls.pc.connectionState, "connected");
    document.hidden = true;
    events.visibilitychange();
    assert.equal(controls.preview.srcObject, null);
    document.hidden = false;
    await events.visibilitychange();
    assert.ok(controls.preview.srcObject);
    events.pagehide();
    const reload = phone("", false, storage);
    await reload.events.pageshow();
    assert.equal(reload.calls.offer.headers["X-Phone-Session"], id);
    reload.controls.toggle.onclick();
    await reload.events.pageshow();
    assert.equal(reload.controls.preview.srcObject, null);
});
