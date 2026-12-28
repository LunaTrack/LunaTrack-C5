#!/usr/bin/env node
// Serves the setup page from its source files with a mock of the device's API,
// to review it in a browser without flashing. Needs only Node.
//
//   node tools/setup_mock.mjs [--port 8080] [--host 127.0.0.1]
//
// The page is at /, and /__mock switches the device's state. Reload to see a
// change to the page's files. docs/SUPERVISOR.md describes the real API, and
// docs/setup-redesign/PLAN.md what is added to it.

import { readFile } from 'node:fs/promises';
import { createServer } from 'node:http';
import { dirname, extname, join, normalize, sep } from 'node:path';
import { fileURLToPath } from 'node:url';

const PAGE_DIR = join(dirname(fileURLToPath(import.meta.url)), '..', 'components', 'setup_portal', 'page');

const CONTENT_TYPES = { '.html': 'text/html; charset=utf-8', '.css': 'text/css; charset=utf-8', '.js': 'text/javascript; charset=utf-8' };

const DEFAULT_NAME = 'LunaTrack-1A2B';
const AP_SSID = setupSsid(DEFAULT_NAME);
const C5_VERSION = '0.1.0+gcd1a83e.3fa81c02';
const FIRST_KEY = 'AmberOtterCedarLanternPebbleRiverTulipVenture';
const NEXT_KEY = 'BrookFinchMapleHarborQuillStoneWillowEmber';

const SCAN_MS = 1500;
const TEST_MS = 1500;
const LOG_LINE_MS = 5000;
const UPLOAD_CHUNK_DELAY_MS = 60;
const SAMPLE_BYTES = 1_420_000;
const MAX_LOG_LINES = 32;

const NETWORKS = [
    { ssid: 'Home Wi-Fi', rssi: -52, channel: 36, band: '5', auth: 'wpa2' },
    { ssid: 'Home Wi-Fi', rssi: -47, channel: 6, band: '2.4', auth: 'wpa2' },
    { ssid: 'Workshop', rssi: -61, channel: 11, band: '2.4', auth: 'wpa2' },
    { ssid: 'Studio-5G', rssi: -68, channel: 149, band: '5', auth: 'wpa3' },
    { ssid: 'Cafe Guest', rssi: -79, channel: 1, band: '2.4', auth: 'open' },
];

const OK_CAMERAS = [
    { status: 3, chip_id: 0x9b },
    { status: 3, chip_id: 0x9b },
    { status: 3, chip_id: 0x9b },
];

// Each way into setup mode, as /api/status would report it.
const SCENARIOS = {
    'first-run': { code: 7, total: 0, timeout: 0, stored: false },
    requested: { code: 0, total: 1, timeout: 0 },
    wifi: { code: 2, total: 5, timeout: 412 },
    capture: { code: 6, total: 5, timeout: 412 },
    camera: {
        code: 5,
        total: 3,
        timeout: 412,
        cameras: [
            { status: 0, chip_id: 0 },
            { status: 0, chip_id: 0 },
            { status: 0, chip_id: 0 },
        ],
    },
    // A bad camera is left out of capture and is not a fault, so this only shows
    // when setup mode was entered for another reason.
    'one-camera': {
        code: 0,
        total: 3,
        timeout: 0,
        cameras: [
            { status: 3, chip_id: 0x9b },
            { status: 7, chip_id: 0x9b },
            { status: 3, chip_id: 0x9b },
        ],
    },
    ag32: { code: 3, total: 2, timeout: 412, ag32Ready: false },
    crash: { code: 1, total: 4, timeout: 0, boots: 3 },
};

const UPDATES = {
    none: { trial: false, rolled_back: false, error: 0, detail: 255 },
    trial: { trial: true, rolled_back: false, error: 0, detail: 255 },
    'rolled-back-camera': { trial: false, rolled_back: true, error: 11, detail: 1 },
    'rolled-back-wifi': { trial: false, rolled_back: true, error: 13, detail: 255 },
    'rolled-back-timeout': { trial: false, rolled_back: true, error: 14, detail: 255 },
};

const SESSION_SETS = {
    three: [
        { id: '3fa81c07d2e4b916', pc_name: 'Studio desktop' },
        { id: 'b24e9d10a7c3f582', pc_name: 'Work laptop' },
        { id: '7c05e6aa19b84d3f', pc_name: '' },
    ],
    eight: [
        { id: '3fa81c07d2e4b916', pc_name: 'Studio desktop' },
        { id: 'b24e9d10a7c3f582', pc_name: 'Work laptop' },
        { id: '7c05e6aa19b84d3f', pc_name: '' },
        { id: '11aa22bb33cc44dd', pc_name: 'A very long computer name, 32 by' },
        { id: '55ee66ff77008811', pc_name: 'Living room PC' },
        { id: '99aabbccddeeff00', pc_name: '<b>markup</b> stays text' },
        { id: '0123456789abcdef', pc_name: '' },
        { id: 'fedcba9876543210', pc_name: 'Old tower' },
    ],
    none: [],
};

// The calls that write a setting to flash.
const SAVES = [
    'POST /api/wifi',
    'POST /api/device',
    'POST /api/key',
    'POST /api/sessions/remove',
    'POST /api/capture/reset',
    'POST /api/factory_reset',
];

const SAMPLES = { newer: '0.1.1+g7d20e1c.a17f0e55', older: '0.0.9+g41bd7e2.90c3d1ab', same: C5_VERSION };

function initialState() {
    return {
        scenario: 'wifi',
        update: 'none',
        lost: false,
        test: 'auto',
        firmware: 'ok',
        scan: 'ok',
        storage: 'ok',
        sessions: [...SESSION_SETS.three],
        key: FIRST_KEY,
        name: DEFAULT_NAME,
        wifi: { stored: true, ssid: 'Home Wi-Fi', band: 0, tx_power: 18 },
        logFlags: 0,
        testing: null,
        started: Date.now(),
        lines: seedLines(),
        lastRestart: null,
    };
}

function seedLines() {
    return [
        [800, 'C5', 2, 'booting ' + C5_VERSION + ', reset reason 3'],
        [1100, 'C5', 2, 'AG32 programmed, waiting for HELLO'],
        [1600, 'AG32', 2, 'boot, bitstream 0123456789abcdef'],
        [1900, 'AG32', 2, 'camera 0 ready, chip 0x9b'],
        [2000, 'AG32', 2, 'camera 1 ready, chip 0x9b'],
        [2100, 'AG32', 2, 'camera 2 ready, chip 0x9b'],
        [2400, 'C5', 2, 'station connecting to Home Wi-Fi on 5 GHz'],
        [3900, 'C5', 1, 'station disconnected, reason 201'],
        [18200, 'C5', 1, 'station disconnected, reason 201'],
        [121400, 'C5', 0, 'no address after 120 s, fault 2'],
        [122100, 'C5', 2, 'setup access point ' + AP_SSID + ' is up, page at http://lunatrack.local/'],
    ].map(([t, src, level, text], seq) => ({ seq, t, src, level, text }));
}

let state = initialState();
let lastAddedLine = Date.now();

function statusJson() {
    const scenario = SCENARIOS[state.scenario];
    const ag32Ready = scenario.ag32Ready !== false;
    const stored = scenario.stored !== false && state.wifi.stored;

    return {
        mode: 'setup',
        fault: { code: scenario.code, total: scenario.total, uptime_s: 121 },
        uptime_s: Math.floor((Date.now() - state.started) / 1000) + 340,
        boots: scenario.boots ?? 0,
        reset_reason: scenario.code === 7 ? 1 : 3,
        timeout_s: scenario.timeout,
        c5_version: C5_VERSION,
        ag32: {
            ready: ag32Ready,
            version: ag32Ready ? '0.1.0+g5f09a21' : '',
            bitstream: ag32Ready ? '0123456789abcdef' : '',
            cameras: ag32Ready ? (scenario.cameras ?? OK_CAMERAS) : [],
        },
        device_name: state.name,
        ap_ssid: AP_SSID,
        ap_ssid_next: setupSsid(state.name),
        wifi: { stored, ssid: stored ? state.wifi.ssid : '', band: state.wifi.band, tx_power: state.wifi.tx_power },
        update: UPDATES[state.update],
        logs: { boot: 14, flags: state.logFlags },
        stations: 1,
    };
}

function addDueLogLines() {
    while (Date.now() - lastAddedLine >= LOG_LINE_MS) {
        lastAddedLine += LOG_LINE_MS;
        state.lines.push({
            seq: state.lines.length,
            t: 122100 + (lastAddedLine - state.started),
            src: 'C5',
            level: 3,
            text: 'setup mode: 1 stations joined, heap free 182344',
        });
    }
}

function testResult() {
    const testing = state.testing;

    if (!testing) return { state: 'idle', reason: 0, address: '', channel: 0 };
    if (Date.now() - testing.at < TEST_MS) return { state: 'running', reason: 0, address: '', channel: 0 };

    const failed = state.test === 'failed' || (state.test === 'auto' && testing.password?.startsWith('wrong'));

    if (failed) return { state: 'failed', reason: state.test === 'failed' ? 201 : 15, address: '', channel: 0 };

    // The strongest network of that name, as a test that allows both bands joins.
    const matches = NETWORKS.filter((network) => network.ssid === testing.ssid).sort((a, b) => b.rssi - a.rssi);

    return { state: 'connected', reason: 0, address: '192.168.1.42', channel: matches[0]?.channel ?? 36 };
}

// The firmware's rule, for the ASCII names this mock is given.
function setupSsid(name) {
    return name.slice(0, 26) + '-Setup';
}

function sampleImage(kind) {
    if (kind === 'wrong') return Buffer.alloc(SAMPLE_BYTES, 0x5a);

    const image = Buffer.alloc(SAMPLE_BYTES);

    image[0] = 0xe9;
    image.writeUInt32LE(0xabcd5432, 32);
    const [, version, hash] = SAMPLES[kind].match(/^(.*)\.([0-9a-f]{8})$/);

    image.write(version, 48, 'latin1');
    image.write('lunatrack', 80, 'latin1');
    image.write(hash, 176, 'hex');
    return image;
}

function sendJson(response, code, value) {
    response.writeHead(code, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
    response.end(JSON.stringify(value));
}

function sendError(response, code, error) {
    sendJson(response, code, { error });
}

async function readForm(request) {
    const chunks = [];

    for await (const chunk of request) chunks.push(chunk);
    return new URLSearchParams(Buffer.concat(chunks).toString('utf8'));
}

async function handleUpload(request, response) {
    // Read slowly, so that the page's progress can be seen.
    const head = [];
    let bytes = 0;

    for await (const chunk of request) {
        if (head.length === 0) head.push(chunk);
        bytes += chunk.length;
        await new Promise((resolve) => setTimeout(resolve, UPLOAD_CHUNK_DELAY_MS));
    }

    if (UPDATES[state.update].trial) return sendError(response, 409, 'running firmware is on trial; restart to roll back, then upload');
    if (state.firmware === 'flash') return sendError(response, 500, 'flash error');
    if (state.firmware === 'invalid' || head[0]?.[0] !== 0xe9) return sendError(response, 400, 'invalid image');
    if (state.firmware === 'too-big') return sendError(response, 400, 'image does not fit');

    return sendJson(response, 200, { ok: true, bytes });
}

async function handleApi(request, response, url) {
    const route = request.method + ' ' + url.pathname;

    if (state.storage === 'flash' && SAVES.includes(route)) return sendError(response, 500, 'flash error');

    switch (route) {
        case 'GET /api/status':
            return sendJson(response, 200, statusJson());

        case 'GET /api/scan':
            await new Promise((resolve) => setTimeout(resolve, SCAN_MS));
            if (state.scan === 'failed') return sendError(response, 500, 'scan failed');
            return sendJson(response, 200, { networks: state.scan === 'empty' ? [] : NETWORKS });

        case 'POST /api/wifi': {
            const form = await readForm(request);

            state.wifi = {
                stored: true,
                ssid: form.get('ssid'),
                band: Number(form.get('band')),
                tx_power: Number(form.get('tx_power') ?? state.wifi.tx_power),
            };
            return sendJson(response, 200, { ok: true });
        }

        case 'POST /api/wifi/test': {
            const form = await readForm(request);

            if (state.testing && Date.now() - state.testing.at < TEST_MS) return sendError(response, 409, 'a test is running');
            state.testing = { at: Date.now(), ssid: form.get('ssid'), password: form.get('password') };
            return sendJson(response, 200, { ok: true });
        }

        case 'GET /api/wifi/test':
            return sendJson(response, 200, testResult());

        case 'POST /api/device': {
            const name = (await readForm(request)).get('name') ?? '';

            if (name && !/^[\x20-\x7e]{1,32}$/.test(name)) return sendError(response, 400, 'bad name');
            state.name = name || DEFAULT_NAME;
            return sendJson(response, 200, { ok: true, name: state.name });
        }

        case 'GET /api/key':
            return sendJson(response, 200, { key: state.key });

        case 'POST /api/key': {
            if ((await readForm(request)).get('confirm') !== 'regenerate') return sendError(response, 400, 'confirm missing');
            state.key = state.key === FIRST_KEY ? NEXT_KEY : FIRST_KEY;
            state.sessions = [];
            return sendJson(response, 200, { key: state.key });
        }

        case 'GET /api/sessions':
            return sendJson(response, 200, { sessions: state.sessions });

        case 'POST /api/sessions/remove': {
            const form = await readForm(request);

            state.sessions = form.get('all') === '1' ? [] : state.sessions.filter((session) => session.id !== form.get('id'));
            return sendJson(response, 200, { ok: true });
        }

        case 'POST /api/capture/reset':
            if ((await readForm(request)).get('confirm') !== 'reset') return sendError(response, 400, 'confirm missing');
            return sendJson(response, 200, { ok: true });

        case 'GET /api/logs': {
            addDueLogLines();

            const cursor = url.searchParams.has('cursor') ? Number(url.searchParams.get('cursor')) : 0;
            const lines = state.lines.slice(cursor, cursor + MAX_LOG_LINES);

            return sendJson(response, 200, { next: cursor + lines.length, skipped: 0, lines });
        }

        case 'POST /api/logs/record': {
            const arm = (await readForm(request)).get('arm') === '1';

            state.logFlags = arm ? state.logFlags | 1 : state.logFlags & ~1;
            return sendJson(response, 200, { ok: true });
        }

        case 'POST /api/logs/clear':
            if ((await readForm(request)).get('confirm') !== 'clear') return sendError(response, 400, 'confirm missing');
            state.logFlags &= ~(1 | 4 | 8);
            return sendJson(response, 200, { ok: true });

        case 'POST /api/firmware':
            return handleUpload(request, response);

        case 'POST /api/restart':
            state.lastRestart = new Date().toLocaleTimeString();
            return sendJson(response, 200, { ok: true });

        case 'POST /api/factory_reset':
            if ((await readForm(request)).get('confirm') !== 'reset') return sendError(response, 400, 'confirm missing');
            state.scenario = 'first-run';
            state.sessions = [];
            state.wifi = { stored: false, ssid: '', band: 0, tx_power: 18 };
            return sendJson(response, 200, { ok: true });

        default:
            return sendError(response, 404, 'no such call');
    }
}

// ---- The control page ----

const CONTROLS = {
    scenario: { label: 'Why it is in setup mode', options: Object.keys(SCENARIOS) },
    update: { label: 'Update outcome', options: Object.keys(UPDATES) },
    sessionSet: { label: 'Paired PCs (sets them now)', options: Object.keys(SESSION_SETS) },
    test: { label: 'Wi-Fi test result (auto: a password starting with "wrong" fails)', options: ['auto', 'failed'] },
    scan: { label: 'Network scan', options: ['ok', 'empty', 'failed'] },
    firmware: { label: 'Firmware upload', options: ['ok', 'invalid', 'too-big', 'flash'] },
    storage: { label: 'Saving settings', options: ['ok', 'flash'] },
    logRecording: { label: 'Saved recording (sets it now)', options: ['none', 'armed', 'stored', 'full', 'recording', 'erasing'] },
    lost: { label: 'Connection', options: ['up', 'lost'] },
};

const LOG_RECORDING_FLAGS = { none: 0, armed: 1, recording: 2, stored: 4, full: 12, erasing: 16 };

function applyControl(key, value) {
    if (key === 'sessionSet' && SESSION_SETS[value]) state.sessions = [...SESSION_SETS[value]];
    else if (key === 'logRecording' && value in LOG_RECORDING_FLAGS) state.logFlags = LOG_RECORDING_FLAGS[value];
    else if (key === 'lost') state.lost = value === 'lost';
    else if (key === 'reset') state = initialState();
    else if (key in CONTROLS && CONTROLS[key].options.includes(value)) {
        state[key] = value;

        // A real device coming back with no credentials has none stored.
        if (key === 'scenario' && value !== 'first-run') state.wifi.stored = state.wifi.ssid !== '';
    }
}

function current(key) {
    if (key === 'lost') return state.lost ? 'lost' : 'up';
    if (key === 'sessionSet') return Object.keys(SESSION_SETS).find((name) => SESSION_SETS[name].length === state.sessions.length);
    if (key === 'logRecording') return Object.keys(LOG_RECORDING_FLAGS).find((name) => LOG_RECORDING_FLAGS[name] === state.logFlags);
    return state[key];
}

function controlPage() {
    const groups = Object.entries(CONTROLS).map(([key, { label, options }]) => {
        const links = options.map((option) => {
            const on = current(key) === option ? ' class="on"' : '';

            return `<a${on} href="/__mock?${key}=${encodeURIComponent(option)}">${option}</a>`;
        });

        return `<section><h2>${label}</h2><p>${links.join('')}</p></section>`;
    });
    const samples = ['newer', 'older', 'same', 'wrong'].map((kind) => `<a href="/__mock/sample/${kind}">${kind}</a>`);

    return `<!doctype html><html lang="en"><head><meta charset="utf-8"><title>Setup page mock</title>
<meta name="viewport" content="width=device-width, initial-scale=1">
<style>
body{margin:0;padding:24px;background:#12111b;color:#ece9f1;font:15px system-ui,sans-serif}
h1{font-size:20px;margin:0 0 4px}
h2{font-size:14px;font-weight:500;color:#a29eb3;margin:20px 0 8px}
p{margin:0;display:flex;flex-wrap:wrap;gap:6px}
a{padding:6px 12px;border-radius:8px;background:#322f45;color:#ece9f1;text-decoration:none}
a.on{background:#cdc2da;color:#2a2234}
.note{color:#a29eb3;display:block;margin-bottom:12px}
</style></head><body>
<h1>Setup page mock</h1>
<span class="note">Status changes show on the page within 5 seconds. Last restart asked for: ${state.lastRestart ?? 'none'}.</span>
<p><a href="/" target="setup-page">Open the page</a><a href="/__mock?reset=1">Reset everything</a></p>
${groups.join('\n')}
<section><h2>Sample firmware files to upload (the "same" one matches the installed version)</h2><p>${samples.join('')}</p></section>
</body></html>`;
}

function handleMock(request, response, url) {
    const sample = url.pathname.match(/^\/__mock\/sample\/(newer|older|same|wrong)$/);

    if (sample) {
        const name = sample[1] === 'wrong' ? 'not-firmware.bin' : `firmware-${sample[1]}.bin`;

        response.writeHead(200, { 'Content-Type': 'application/octet-stream', 'Content-Disposition': `attachment; filename="${name}"` });
        response.end(sampleImage(sample[1]));
        return;
    }

    if (url.search) {
        for (const [key, value] of url.searchParams) applyControl(key, value);

        // Back to the plain address, so that a reload does not apply it again.
        response.writeHead(303, { Location: '/__mock' });
        response.end();
        return;
    }

    response.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8', 'Cache-Control': 'no-store' });
    response.end(controlPage());
}

async function handleFile(response, pathname) {
    const relative = normalize(pathname === '/' ? 'index.html' : pathname.slice(1));
    const inside = !relative.startsWith('..') && !relative.includes(`..${sep}`);
    const type = CONTENT_TYPES[extname(relative)];

    if (!inside || !type) {
        response.writeHead(404);
        response.end();
        return;
    }

    try {
        const body = await readFile(join(PAGE_DIR, relative));

        response.writeHead(200, { 'Content-Type': type, 'Cache-Control': 'no-store' });
        response.end(body);
    } catch {
        response.writeHead(404);
        response.end();
    }
}

const server = createServer((request, response) => {
    const url = new URL(request.url, 'http://mock');

    if (url.pathname.startsWith('/__mock')) return handleMock(request, response, url);

    // A lost connection fails like a network error, not like an HTTP error.
    if (state.lost && (url.pathname.startsWith('/api/') || url.pathname === '/logs.txt')) {
        response.socket.destroy();
        return undefined;
    }

    if (url.pathname.startsWith('/api/')) return handleApi(request, response, url);

    if (url.pathname === '/logs.txt') {
        addDueLogLines();
        response.writeHead(200, { 'Content-Type': 'text/plain; charset=utf-8', 'Content-Disposition': 'attachment; filename="logs.txt"' });
        response.end(state.lines.map((line) => `[${(line.t / 1000).toFixed(1)} s] ${line.src} ${'EWID'[line.level]} ${line.text}`).join('\n') + '\n');
        return undefined;
    }

    return handleFile(response, url.pathname);
});

function option(name, fallback) {
    const index = process.argv.indexOf('--' + name);

    return index >= 0 ? process.argv[index + 1] : fallback;
}

const port = Number(option('port', 8080));
const host = option('host', '127.0.0.1');

server.listen(port, host, () => {
    console.log(`Setup page:   http://localhost:${port}/`);
    console.log(`Device state: http://localhost:${port}/__mock`);
});
