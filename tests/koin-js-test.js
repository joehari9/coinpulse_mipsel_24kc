"use strict";

const assert = require("node:assert/strict");
const fs = require("node:fs");
const vm = require("node:vm");

function node() {
    return {
        style: { display: "" },
        dataset: {},
        textContent: "",
        parentNode: { style: { display: "" } },
        addEventListener: function () {},
        querySelector: function () {
            return { value: "fas-test" };
        },
        getAttribute: function () { return "/portal"; }
    };
}

let domReady;
const nodes = {};
[
    "sessionPanel", "startPanel", "saldo", "connectButton",
    "cancelButton", "countdown", "sessionInfo", "refreshForm",
    "startForm", "connectForm"
].forEach(function (id) { nodes[id] = node(); });

let eventSource;
class FakeEventSource {
    constructor(url) {
        this.url = url;
        this.listeners = {};
        this.closed = false;
        eventSource = this;
    }
    addEventListener(name, callback) {
        this.listeners[name] = callback;
    }
    close() { this.closed = true; }
    emit(name) {
        assert.equal(typeof this.listeners[name], "function",
            "missing EventSource listener: " + name);
        this.listeners[name]();
    }
    simulateTransportError() {
        if (typeof this.onerror === "function") this.onerror(new Error("simulated transport error"));
    }
    simulateReconnect() {
        assert.equal(this.closed, false, "application closed EventSource after transport error");
        this.emit("status");
    }
}

let fetchCalls = 0;
let activeFetches = 0;
let maxActiveFetches = 0;
let resolveFirst;
const firstFetch = new Promise(function (resolve) {
    resolveFirst = resolve;
});

function response(data) {
    return {
        ok: true,
        status: 200,
        text: function () { return Promise.resolve(JSON.stringify(data)); }
    };
}

function fetchStub() {
    fetchCalls += 1;
    activeFetches += 1;
    maxActiveFetches = Math.max(maxActiveFetches, activeFetches);

    const result = fetchCalls === 1 ?
        firstFetch.then(function (value) { return value; }) :
        Promise.resolve(response({
            success: true,
            active: 1,
            balance: 1000,
            committed: 0,
            paid_amount: 0,
            remaining: 55
        }));

    return result.finally(function () {
        activeFetches -= 1;
    });
}

const document = {
    getElementById: function (id) { return nodes[id] || null; },
    addEventListener: function (name, callback) {
        if (name === "DOMContentLoaded") domReady = callback;
    }
};

const windowListeners = {};
const window = {
    EventSource: FakeEventSource,
    setInterval: function () { return 1; },
    clearInterval: function () {},
    addEventListener: function (name, callback) {
        windowListeners[name] = callback;
    },
    koinPaymentInProgress: false,
    koinSessionActive: false
};

const context = {
    window: window,
    document: document,
    EventSource: FakeEventSource,
    fetch: fetchStub,
    console: console
};

vm.runInNewContext(fs.readFileSync("koin.js", "utf8"), context);
assert.equal(typeof domReady, "function", "DOMContentLoaded handler not registered");
domReady();

assert.equal(fetchCalls, 1, "page load should issue one initial STATUS request");
assert.ok(eventSource, "SSE connection was not created");
assert.equal(eventSource.url, "http://10.10.10.1:8080/events",
    "SSE endpoint changed unexpectedly");

for (let i = 0; i < 20; i += 1) {
    eventSource.emit("status");
}
assert.equal(fetchCalls, 1,
    "SSE burst created overlapping STATUS requests");

resolveFirst(response({
    success: true,
    active: 1,
    balance: 500,
    committed: 0,
    paid_amount: 0,
    remaining: 60
}));

async function finish() {
    for (let i = 0; i < 8; i += 1) {
        await new Promise(function (resolve) { setImmediate(resolve); });
    }

    assert.equal(fetchCalls, 2,
        "queued SSE notifications should produce exactly one follow-up STATUS request");
    assert.equal(maxActiveFetches, 1,
        "more than one STATUS request was active at the same time");
    assert.equal(nodes.saldo.textContent, "1000",
        "latest STATUS response was not rendered");

    // Model the same EventSource object surviving a transport error and
    // delivering a status event after its connection has recovered.
    eventSource.simulateTransportError();
    assert.equal(eventSource.closed, false,
        "transient transport error must not close EventSource");
    eventSource.simulateReconnect();
    for (let i = 0; i < 8; i += 1) {
        await new Promise(function (resolve) { setImmediate(resolve); });
    }
    assert.equal(fetchCalls, 3,
        "status notification after simulated reconnect should refresh STATUS");
    assert.equal(maxActiveFetches, 1,
        "reconnect notification created overlapping STATUS requests");

    const pageEventSource = eventSource;
    assert.equal(typeof windowListeners.pagehide, "function",
        "pagehide cleanup handler was not registered");
    assert.equal(typeof windowListeners.pageshow, "function",
        "pageshow restore handler was not registered");
    windowListeners.pagehide();
    assert.equal(pageEventSource.closed, true,
        "pagehide should close the active SSE connection");

    const callsBeforeRestore = fetchCalls;
    windowListeners.pageshow({ persisted: true });
    assert.notEqual(eventSource, pageEventSource,
        "BFCache restore should create a fresh EventSource");
    assert.equal(eventSource.closed, false,
        "restored EventSource should remain open");
    for (let i = 0; i < 8; i += 1) {
        await new Promise(function (resolve) { setImmediate(resolve); });
    }
    assert.equal(fetchCalls, callsBeforeRestore + 1,
        "BFCache restore should refresh STATUS exactly once");
    assert.equal(maxActiveFetches, 1,
        "BFCache restore created overlapping STATUS requests");

    console.log("PASS: initial STATUS, SSE burst coalescing, reconnect refresh, pagehide cleanup, and BFCache restore");
}

finish().catch(function (error) {
    console.error(error);
    process.exitCode = 1;
});
