// What every section shares: API calls, polling, tabs, the connection banner,
// the confirmation sheet, the screen after a restart, and shared wording.
const App = (() => {
    'use strict';

    const STATUS_POLL_MS = 5000;
    const TABS = ['status', 'wifi', 'device', 'logs', 'update'];

    const FAULTS = {
        0: 'requested',
        1: 'crash loop',
        2: 'Wi-Fi station failure',
        3: 'AG32 unreachable',
        4: 'AG32 programming failed',
        5: 'camera fault',
        6: 'capture fault loop',
        7: 'no Wi-Fi credentials',
    };

    const RESET_REASONS = {
        1: 'Powered on',
        2: 'Reset button',
        3: 'Restarted by the device',
        4: 'Crash',
        5: 'Stopped responding',
        6: 'Stopped responding',
        7: 'Stopped responding',
        8: 'Woke from sleep',
        9: 'Power dropped',
    };

    const CAMERA_NAMES = ['Left eye', 'Right eye', 'Face'];

    const LED_BLUE = '#98b6dc';
    const LED_GREEN = '#96cfb5';
    const LED_AMBER = '#e6b88d';
    const LED_PURPLE = '#cdc2da';

    const sections = {};

    let status = null;
    let stopped = false;
    let tab = 'status';
    let sheetDone = null;
    let sheetOpener = null;

    const $ = (id) => document.getElementById(id);

    // Creates an element. Text goes in as text, so names from the network can
    // never become markup.
    function el(tag, className, text) {
        const node = document.createElement(tag);

        if (className) node.className = className;
        if (text !== undefined) node.textContent = text;
        return node;
    }

    // ---- API ----

    function setLost(lost) {
        if (stopped) lost = false;

        const banner = $('lost');

        banner.hidden = !lost;
        if (lost) $('lost-hint').textContent = 'If your phone left this network, join ' + apName() + ' again.';
    }

    function apName() {
        return status && status.ap_ssid ? status.ap_ssid : 'the device\'s network';
    }

    // A new device name renames the network at the restart.
    function nextApName() {
        return status && status.ap_ssid_next ? status.ap_ssid_next : apName();
    }

    // The words for an error the device answered with.
    function errorText(error) {
        if (error === 'flash error') return 'Couldn\'t write to the device\'s storage. Try again.';

        return error || 'The device answered with an error.';
    }

    // Resolves with the parsed JSON, and rejects with { message, net }. net means
    // the device could not be reached at all. quiet keeps the banner out of it, for
    // calls that expect the radio to move underneath them.
    async function api(method, path, fields, { quiet = false } = {}) {
        const options = { method, cache: 'no-store' };

        if (fields) options.body = new URLSearchParams(fields);

        let response;

        try {
            response = await fetch(path, options);
        } catch {
            if (!quiet) setLost(true);
            throw { message: 'Couldn\'t reach the device. Check that you are still on its network.', net: true };
        }

        if (!quiet) setLost(false);

        const text = await response.text();
        let json = null;

        try {
            json = JSON.parse(text);
        } catch {
            // Handled below, as a response without JSON.
        }

        if (!response.ok) throw { message: errorText(json && json.error), net: false, status: response.status };
        if (!json) throw { message: 'The device sent an unreadable answer.', net: false };
        return json;
    }

    async function pollStatus() {
        if (stopped) return;

        try {
            status = await api('GET', '/api/status');
            applyStatus();
        } catch {
            // The banner says so; the next poll tries again.
        }

        setTimeout(pollStatus, STATUS_POLL_MS);
    }

    function applyStatus() {
        $('bar-name').textContent = status.device_name;

        for (const section of Object.values(sections)) {
            if (section.onStatus) section.onStatus(status);
        }
    }

    // Asks for /api/status now, after an action that changes it.
    async function refresh() {
        status = await api('GET', '/api/status');
        applyStatus();
    }

    // ---- Tabs ----

    function go(next) {
        if (!TABS.includes(next)) next = 'status';
        tab = next;

        for (const name of TABS) $('tab-' + name).hidden = name !== next;
        for (const item of document.querySelectorAll('.dock-item')) {
            const on = item.dataset.tab === next;

            item.classList.toggle('on', on);
            if (on) item.setAttribute('aria-current', 'page');
            else item.removeAttribute('aria-current');
        }

        // Replaces the entry, so that the phone's back button leaves the page and
        // does not walk through every tab. A reload stays on the tab.
        history.replaceState(null, '', '#' + next);
        window.scrollTo(0, 0);

        const section = sections[next];

        if (section && section.onShow) section.onShow();
    }

    // ---- Sheet ----

    function closeSheet(answer) {
        $('scrim').hidden = true;
        document.documentElement.classList.remove('locked');
        if (sheetOpener) sheetOpener.focus();

        const done = sheetDone;

        sheetDone = null;
        sheetOpener = null;
        if (done) done(answer);
    }

    // Opens the confirmation sheet and resolves with whether the person agreed.
    // tone is 'danger' or 'primary'.
    function confirm({ title, points, confirm: label, tone = 'danger' }) {
        if (sheetDone) closeSheet(false);

        $('sheet-title').textContent = title;
        $('sheet-points').replaceChildren(...points.map((point) => el('li', '', point)));
        $('sheet-confirm').textContent = label;
        $('sheet-confirm').className = 'btn ' + tone;
        $('scrim').hidden = false;
        document.documentElement.classList.add('locked');

        sheetOpener = document.activeElement;
        $('sheet').focus();

        return new Promise((resolve) => {
            sheetDone = resolve;
        });
    }

    // ---- After a restart ----

    const DONE = {
        wifi: (ssid) => ({
            title: 'Saved. Connecting to ' + ssid,
            body: 'The device is restarting. Your phone will go back to its usual network.',
            leds: [
                [LED_BLUE, 'Blue: starting and connecting.'],
                [LED_GREEN, 'Breathing green: ready. Open LunaTrack on your PC.'],
                [LED_AMBER, 'Pulsing amber after about 2 minutes: it couldn\'t connect. Join ' + nextApName() + ' and open this page again.'],
            ],
        }),
        restart: () => ({
            title: 'Restarting normally',
            body: 'The device is leaving setup mode. Your phone will go back to its usual network.',
            leds: [
                [LED_BLUE, 'Blue: starting and connecting.'],
                [LED_GREEN, 'Breathing green: ready. Open LunaTrack on your PC.'],
                [LED_AMBER, 'Pulsing amber: back in setup mode. Join ' + nextApName() + ' and open this page again.'],
            ],
        }),
        update: () => ({
            title: 'Restarting into the new firmware',
            body: 'It runs a self-test first. Don\'t unplug the device while the light is purple.',
            leds: [
                [LED_PURPLE, 'Breathing purple: running the self-test, for up to a minute.'],
                [LED_GREEN, 'Breathing green: the update worked.'],
                [LED_AMBER, 'Pulsing amber: back in setup mode. Join ' + nextApName() + ' and open this page. Status says whether the update worked.'],
            ],
        }),
        reset: () => ({
            title: 'Factory reset done',
            body: 'The device is restarting with no Wi-Fi settings, so it comes back in setup mode.',
            leds: [[LED_AMBER, 'Pulsing amber: ready. Join ' + nextApName() + ' with the device key and open this page.']],
        }),
    };

    // Replaces the page with what happens next. The device is gone after this, so
    // polling ends for good. detail is the network name for 'wifi'.
    function finish(kind, detail) {
        const info = DONE[kind](detail);

        stopped = true;
        setLost(false);

        for (const name of TABS) $('tab-' + name).hidden = true;
        $('bar').hidden = true;
        $('dock').hidden = true;

        $('done-title').textContent = info.title;
        $('done-body').textContent = info.body;
        $('done-leds').replaceChildren(
            ...info.leds.map(([color, text]) => {
                const row = el('div', 'led');
                const dot = el('span', 'led-dot');

                dot.style.background = color;
                row.append(dot, el('span', '', text));
                return row;
            }),
        );
        $('done').hidden = false;
        window.scrollTo(0, 0);
    }

    // Restarts the device and shows what happens next. Rejects like api().
    async function restart(kind = 'restart') {
        await api('POST', '/api/restart');
        finish(kind);
    }

    // ---- Shared wording ----

    // The setup reason, for the Device information panel: '2, Wi-Fi station failure'.
    function faultText(code) {
        return code + ', ' + (FAULTS[code] || 'unknown');
    }

    function resetText(reason) {
        return RESET_REASONS[reason] || 'Unknown';
    }

    // A camera's name and state from its HELLO bits: 1 present, 2 configured, 4 faulted.
    function cameraText(index, cameraStatus, ag32Ready) {
        const name = CAMERA_NAMES[index] || 'Camera ' + (index + 1);

        if (!ag32Ready) return { name, state: 'Unknown', tone: 'warn' };
        if (!(cameraStatus & 1)) return { name, state: 'Not found', tone: 'bad' };
        if (cameraStatus & 4) return { name, state: 'Stopped', tone: 'bad' };
        if (!(cameraStatus & 2)) return { name, state: 'Not ready', tone: 'warn' };
        return { name, state: 'OK', tone: 'ok' };
    }

    // Why an update did not stick, from the error and detail in status.update.
    function updateWhy(error, detail) {
        const camera = 'Camera ' + (detail + 1);

        switch (error) {
            case 8:
                return 'The camera controller firmware in the file is damaged';
            case 9:
                return 'Installing the camera controller firmware failed';
            case 10:
                return 'The camera controller didn\'t accept the new firmware';
            case 11:
                return camera + ' stopped responding during its self-test';
            case 12:
                return camera + ' stopped capturing during its self-test';
            case 13:
                return 'Wi-Fi stopped working during the self-test';
            case 14:
                return 'The self-test didn\'t finish in time';
            case 15:
                return 'The device restarted during its self-test';
            default:
                return 'The new firmware failed its self-test';
        }
    }

    // ---- Start ----

    // Registers a section. html is its static markup, put into <main id="tab-name">
    // before init(root) runs. Dynamic text is set later with textContent, never in
    // html. onStatus(status) runs on every /api/status, onShow() when its tab opens.
    function section(name, definition) {
        sections[name] = definition;
    }

    function start() {
        for (const [name, definition] of Object.entries(sections)) {
            const root = $('tab-' + name);

            root.innerHTML = definition.html;
            if (definition.init) definition.init(root);
        }

        for (const item of document.querySelectorAll('.dock-item')) {
            item.addEventListener('click', () => go(item.dataset.tab));
        }

        $('sheet-cancel').addEventListener('click', () => closeSheet(false));
        $('sheet-confirm').addEventListener('click', () => closeSheet(true));
        $('scrim').addEventListener('click', (event) => {
            if (event.target === $('scrim')) closeSheet(false);
        });
        document.addEventListener('keydown', (event) => {
            if (event.key === 'Escape' && sheetDone) closeSheet(false);
        });

        go(location.hash.slice(1) || 'status');
        pollStatus();
    }

    return {
        $,
        el,
        api,
        refresh,
        go,
        confirm,
        finish,
        restart,
        section,
        start,
        faultText,
        resetText,
        cameraText,
        updateWhy,
        // The section objects, so that one can call another: sections.device.askCapture().
        sections,
        // The latest /api/status, null before the first answer.
        status: () => status,
        // True once the page has handed over to the done screen.
        stopped: () => stopped,
        // Shows or hides the mark on the Status tab of the dock.
        setAttention: (on) => {
            $('pip').hidden = !on;
        },
    };
})();
