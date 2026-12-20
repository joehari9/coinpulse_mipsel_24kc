"use strict";

const assert = require("node:assert/strict");
const fs = require("node:fs");
const vm = require("node:vm");

function node() {
    const listeners = {};
    return {
        listeners: listeners,
        style: { display: "" },
        dataset: {},
        textContent: "",
        parentNode: { style: { display: "" } },
        addEventListener: function (name, callback) {
            listeners[name] = callback;
        },
        querySelector: function () {
            return { value: "fas-test" };
        },
        getAttribute: function () { return "/portal"; },
        submit: function () { this.submitCount = (this.submitCount || 0) + 1; }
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
let payCalls = 0;
let statusCalls = 0;
let statusData = { success: true, active: 1, balance: 1000, committed: 0, paid_amount: 0, remaining: 55 };
let activeFetches = 0;
let maxActiveFetches = 0;
let payResponse = response({
    success: false,
    error: "simulated_payment_failure"
});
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

function fetchStub(url) {
    fetchCalls += 1;
    if (url.indexOf("action%3Dpay") !== -1) payCalls += 1;
    if (url.indexOf("action%3Dstatus") !== -1) statusCalls += 1;
    activeFetches += 1;
    maxActiveFetches = Math.max(maxActiveFetches, activeFetches);

    const result = url.indexOf("action%3Dpay") !== -1 ?
        Promise.resolve(payResponse) :
        (statusCalls === 1 ?
            firstFetch.then(function (value) { return value; }) :
            Promise.resolve(response(statusData)));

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

    // A failed payment request must restore notifications and refresh STATUS.
    const beforePaymentFailure = eventSource;
    const statusBeforePaymentFailure = statusCalls;
    assert.equal(typeof nodes.connectForm.listeners.submit, "function",
        "connect form submit handler was not registered");
    nodes.connectForm.listeners.submit({ preventDefault: function () {} });
    for (let i = 0; i < 8; i += 1) {
        await new Promise(function (resolve) { setImmediate(resolve); });
    }
    assert.equal(payCalls, 1, "payment failure scenario did not call pay");
    assert.notEqual(eventSource, beforePaymentFailure,
        "failed payment should create a fresh SSE connection");
    assert.equal(beforePaymentFailure.closed, true,
        "payment attempt should close the previous SSE connection");
    assert.equal(eventSource.closed, false,
        "SSE should be open again after payment failure");
    assert.equal(window.koinPaymentInProgress, false,
        "payment-in-progress flag should reset after failure");
    assert.equal(statusCalls, statusBeforePaymentFailure + 1,
        "failed payment should trigger exactly one STATUS refresh");
    assert.equal(maxActiveFetches, 1,
        "payment failure recovery created overlapping requests");

    // A successful COMMIT must submit the original ThemeSpec form exactly once.
    payResponse = response({
        success: true,
        paid_amount: 500,
        duration_minutes: 30
    });
    const beforeSuccessfulPayment = eventSource;
    nodes.connectForm.listeners.submit({ preventDefault: function () {} });
    for (let i = 0; i < 8; i += 1) {
        await new Promise(function (resolve) { setImmediate(resolve); });
    }
    assert.equal(payCalls, 2, "successful payment scenario did not call pay");
    assert.equal(nodes.connectForm.submitCount, 1,
        "successful COMMIT should submit the original form exactly once");
    assert.equal(beforeSuccessfulPayment.closed, true,
        "successful payment should keep SSE closed while navigating");
    assert.equal(window.koinPaymentInProgress, true,
        "successful payment should keep the in-progress guard until navigation");

    // Simulate reopening/restoring the portal after COMMIT. STATUS must
    // reconstruct the pending-payment UI from durable backend state.
    statusData = {
        success: true,
        active: 0,
        balance: 0,
        committed: 1,
        paid_amount: 1000,
        remaining: 0
    };
    window.koinPaymentInProgress = false;
    window.koinSessionActive = true;
    windowListeners.pageshow({ persisted: true });
    for (let i = 0; i < 8; i += 1) {
        await new Promise(function (resolve) { setImmediate(resolve); });
    }
    assert.equal(nodes.startPanel.style.display, "none",
        "pending committed payment should hide the start panel after restore");
    assert.equal(nodes.sessionPanel.style.display, "",
        "pending committed payment should restore the payment panel");
    assert.equal(nodes.saldo.textContent, "1000",
        "pending committed payment should restore the paid amount");
    assert.equal(nodes.connectButton.style.display, "",
        "pending committed payment should show HUBUNGKAN INTERNET");
    assert.equal(nodes.cancelButton.style.display, "none",
        "pending committed payment must not show CANCEL");
    assert.match(nodes.sessionInfo.textContent, /Pembayaran tersimpan/,
        "pending committed payment should explain how to resume");

    // Guard the JavaScript test fixture against accidental ThemeSpec ID drift.
    const theme = fs.readFileSync("theme_wifi_koin.sh", "utf8");
    assert.match(theme, /case "\$PAYMENT_ACTIVE:\$PAYMENT_COMMITTED" in[\\s\\S]*?1:0\\|0:1\\) SESSION_VISIBLE=1/,
        "ThemeSpec must restore the payment panel for active sessions and pending committed payments");
    assert.match(theme, /id="connectForm"/,
        "ThemeSpec must render the connectForm used by koin.js");
    assert.match(theme, /id="connectButton"/,
        "ThemeSpec must render the connectButton used by koin.js");
    assert.match(theme, /name="continue" value="clicked"/,
        "ThemeSpec must preserve the native continue flow");
    assert.match(theme, /name="landing" value="yes"/,
        "ThemeSpec must preserve the landing-page marker");

    assert.match(theme, /payment_client_is_authenticated\(\)[\s\S]*?\$\{NDSCTL:-\/usr\/bin\/ndsctl\}.*json "\$clientmac"[\s\S]*?jsonfilter -e '@\.state'[\s\S]*?\[ "\$CLIENT_STATE" = "Authenticated" \][\s\S]*?@\.session_start[\s\S]*?\[ "\$CLIENT_SESSION_START" -ge "\$PAYMENT_COMMITTED_AT" \]/,
        "ThemeSpec must match authenticated session_start to the committed payment before ACK");
    assert.match(theme, /if payment_client_is_authenticated; then[\s\S]*?ndsstatus="authenticated"[\s\S]*?else[\s\S]*?auth_log[\s\S]*?fi[\s\S]*?if \[ "\$ndsstatus" = "authenticated" \]; then/,
        "ThemeSpec must skip repeated auth_log for authenticated clients so pending ACK can be retried");
    assert.match(theme, /if payment_ack; then/,
        "ThemeSpec must branch on ACK success instead of swallowing its result");
    assert.match(theme, /Pembayaran berhasil dikonfirmasi/,
        "ThemeSpec must show the successful ACK confirmation message");
    assert.match(theme, /Autentikasi berhasil\. Konfirmasi pembayaran masih menunggu penyelesaian\./,
        "ThemeSpec must preserve the pending-confirmation message when ACK fails");

    console.log("PASS: initial STATUS, SSE burst coalescing, reconnect refresh, pagehide cleanup, BFCache restore, payment failure recovery, successful COMMIT form submission, and ThemeSpec selectors");
}

finish().catch(function (error) {
    console.error(error);
    process.exitCode = 1;
});
