App.section('status', (() => {
    'use strict';

    // One entry per way into setup mode: what happened, and the one thing to do next.
    const SCENARIOS = {
        'first-run': {
            title: 'Connect to your Wi-Fi',
            body: 'This device has no network yet. Choose one so your PC can find it.',
            cta: 'Choose a network', ctaTab: 'wifi', second: 'See device details', secondTab: 'device',
        },
        requested: {
            title: 'Setup mode',
            body: 'Started from the PC or the button on the device. Change what you need, then restart.',
            cta: 'Change Wi-Fi', ctaTab: 'wifi', second: 'Restart normally', secondDone: 'restart',
        },
        wifi: {
            title: 'Couldn\'t connect to Wi-Fi',
            body: 'The device couldn\'t connect. Check the password and band, then save again.',
            cta: 'Fix Wi-Fi', ctaTab: 'wifi', second: 'Try again', secondDone: 'restart',
        },
        capture: {
            title: 'Cameras keep stopping',
            body: 'They stopped too many times in a row. A saved camera setting may be the cause. Resetting them keeps your Wi-Fi and paired PCs.',
            cta: 'Reset camera settings', ctaTab: 'device', ctaDialog: 'capture', second: 'See the logs', secondTab: 'logs',
        },
        camera: {
            title: 'No camera started',
            body: 'None of the cameras started. Check that their cables are seated, then restart.',
            cta: 'Restart and try again', ctaDone: 'restart', second: 'See the logs', secondTab: 'logs',
        },
        ag32: {
            title: 'The camera controller isn\'t responding',
            body: 'It didn\'t respond after several tries. Restart to try again. If it keeps happening, save the logs.',
            cta: 'Restart and try again', ctaDone: 'restart', second: 'See the logs', secondTab: 'logs',
        },
        crash: {
            title: 'The device keeps restarting',
            body: 'It restarted several times without settling. Try a firmware update, or check the logs to see why.',
            cta: 'See the logs', ctaTab: 'logs', second: 'Update firmware', secondTab: 'update',
        },
    };

    // Setup reason code from fault.code; any other code is treated as a crash.
    const SCENARIO_BY_CODE = {
        7: 'first-run',
        0: 'requested',
        2: 'wifi',
        6: 'capture',
        5: 'camera',
        3: 'ag32',
        4: 'ag32',
        1: 'crash',
    };

    const CAMERA_COUNT = 3;

    const html = `
        <div class="panel hero" id="status-hero" hidden>
            <h2 id="status-title"></h2>
            <p class="hint" id="status-body"></p>
            <div class="btn-row">
                <button class="btn primary" type="button" id="status-cta"></button>
                <button class="btn" type="button" id="status-second"></button>
            </div>
            <p class="hint bad" id="status-error" role="alert" hidden></p>
            <p class="hint" id="status-leaves" hidden>It stays here while you're connected. Ten minutes after you disconnect, it tries to start normally again.</p>
        </div>

        <div class="notice warn" id="status-rolled-back" role="status" hidden>
            <p id="status-rolled-back-title"></p>
            <p id="status-rolled-back-why"></p>
        </div>
        <div class="notice" id="status-trial" role="status" hidden>
            <p>New firmware is running its self-test.</p>
            <p>This takes up to a minute. If it fails, the previous firmware comes back on its own.</p>
        </div>

        <div class="tiles" id="status-tiles"></div>

        <div class="cols">
            <section class="panel">
                <h2>Cameras</h2>
                <div class="rows" id="status-cameras"></div>
            </section>

            <section class="panel">
                <h2>About this device</h2>
                <dl>
                    <dt>Name</dt><dd id="status-name"></dd>
                    <dt>Setup network</dt><dd id="status-ap"></dd>
                    <dt>Saved Wi-Fi</dt><dd id="status-saved"></dd>
                    <dt>Connected now</dt><dd class="num" id="status-stations"></dd>
                    <dt>Running for</dt><dd class="num" id="status-uptime"></dd>
                    <dt>Last restart</dt><dd id="status-reset"></dd>
                </dl>
            </section>
        </div>
    `;

    const TILE_NAMES = ['Firmware', 'Camera controller', 'Cameras', 'Wi-Fi'];

    const tiles = [];
    let scenarioKey = null;
    let busy = false;

    // "45 s", "5 min 40 s", "2 h 5 min".
    function durationText(seconds) {
        const total = Math.max(0, Math.floor(seconds));
        const hours = Math.floor(total / 3600);
        const minutes = Math.floor((total % 3600) / 60);
        const rest = total % 60;

        if (hours > 0) return hours + ' h ' + minutes + ' min';
        if (minutes > 0) return minutes + ' min ' + rest + ' s';
        return rest + ' s';
    }

    function setTile(index, tone, value) {
        const tile = tiles[index];

        tile.node.className = 'tile ' + tone;
        tile.value.textContent = value;
    }

    // Shows the error under the buttons, or hides it when message is empty.
    function setError(message) {
        const error = App.$('status-error');

        error.textContent = message || '';
        error.hidden = !message;
    }

    async function restart() {
        if (busy) return;
        busy = true;
        setError('');
        App.$('status-cta').disabled = true;
        App.$('status-second').disabled = true;

        try {
            await App.restart();
        } catch (error) {
            setError(error.message);
            App.$('status-cta').disabled = false;
            App.$('status-second').disabled = false;
        } finally {
            busy = false;
        }
    }

    // Wires a hero button to what the scenario says it does.
    function bindButton(button, label, tab, done, dialog) {
        button.textContent = label;
        button.onclick = () => {
            if (done) {
                restart();
                return;
            }

            App.go(tab);
            if (dialog === 'capture' && App.sections.device && App.sections.device.askCapture) {
                App.sections.device.askCapture();
            }
        };
    }

    function showHero(status, key, ssid) {
        const scenario = SCENARIOS[key];
        const hero = App.$('status-hero');

        hero.hidden = false;

        // Only a scenario change needs the buttons rewired; the text can be set freely.
        App.$('status-title').textContent = key === 'wifi' && ssid
            ? 'Couldn\'t connect to ' + ssid
            : scenario.title;
        App.$('status-body').textContent = scenario.body;

        if (key !== scenarioKey) {
            scenarioKey = key;
            setError('');
            bindButton(App.$('status-cta'), scenario.cta, scenario.ctaTab, scenario.ctaDone, scenario.ctaDialog);
            bindButton(App.$('status-second'), scenario.second, scenario.secondTab, scenario.secondDone);
        }

        App.$('status-leaves').hidden = !(status.timeout_s > 0);
    }

    function showNotices(update) {
        const rolledBack = !!update.rolled_back;

        App.$('status-rolled-back').hidden = !rolledBack;
        App.$('status-trial').hidden = !update.trial;

        if (rolledBack) {
            App.$('status-rolled-back-title').textContent = 'The last update didn\'t work.';
            App.$('status-rolled-back-why').textContent =
                App.updateWhy(update.error, update.detail) + ', so the previous firmware was restored.';
        }
    }

    function showTiles(status, code, key) {
        const { ag32, wifi } = status;
        const cameras = ag32.cameras || [];
        const readyCount = cameras.filter((camera, index) => App.cameraText(index, camera.status, ag32.ready).tone === 'ok').length;
        const total = Math.max(cameras.length, CAMERA_COUNT);

        // Firmware
        const version = String(status.c5_version || '').split('+')[0];

        if (key === 'crash') setTile(0, 'bad', 'Keeps restarting');
        else setTile(0, 'ok', version);

        // Camera controller
        if (ag32.ready) setTile(1, 'ok', 'Ready');
        else setTile(1, 'bad', 'Not responding');

        // Cameras
        if (!ag32.ready) setTile(2, 'warn', 'Unknown');
        else if (code === 6) setTile(2, 'bad', 'Keep stopping');
        else if (readyCount === 0) setTile(2, 'bad', 'None ready');
        else setTile(2, readyCount === total ? 'ok' : 'bad', readyCount + ' of ' + total + ' ready');

        // Wi-Fi
        if (code === 7) setTile(3, 'warn', 'Not set up');
        else if (code === 2) setTile(3, 'bad', 'Can\'t connect');
        else if (wifi.stored) setTile(3, 'ok', wifi.ssid + ' saved');
        else setTile(3, 'warn', 'Not set up');
    }

    function showCameras(ag32) {
        const list = ag32.cameras && ag32.cameras.length ? ag32.cameras : Array.from({ length: CAMERA_COUNT }, () => ({ status: 0 }));
        const rows = list.map((camera, index) => {
            const info = App.cameraText(index, camera.status, ag32.ready);
            const row = App.el('div', 'row');

            row.append(App.el('span', '', info.name), App.el('span', 'badge ' + info.tone, info.state));
            return row;
        });

        App.$('status-cameras').replaceChildren(...rows);
    }

    function showAbout(status) {
        const stations = status.stations;

        App.$('status-name').textContent = status.device_name;
        App.$('status-ap').textContent = status.ap_ssid_next && status.ap_ssid_next !== status.ap_ssid
            ? status.ap_ssid + ' (' + status.ap_ssid_next + ' after a restart)'
            : status.ap_ssid;
        App.$('status-saved').textContent = status.wifi.stored && status.wifi.ssid ? status.wifi.ssid : 'None';
        App.$('status-stations').textContent = stations === 1 ? '1 phone or computer' : stations + ' phones or computers';
        App.$('status-uptime').textContent = durationText(status.uptime_s);
        App.$('status-reset').textContent = App.resetText(status.reset_reason);
    }

    function init() {
        const container = App.$('status-tiles');

        for (const name of TILE_NAMES) {
            const node = App.el('div', 'tile ok');
            const value = App.el('span', 'tile-value');

            node.append(App.el('span', 'tile-name', name), value);
            container.append(node);
            tiles.push({ node, value });
        }
    }

    function onStatus(status) {
        const code = status.fault.code;
        const key = SCENARIO_BY_CODE[code] || 'crash';

        showHero(status, key, status.wifi.stored ? status.wifi.ssid : '');
        showNotices(status.update);
        showTiles(status, code, key);
        showCameras(status.ag32);
        showAbout(status);

        App.setAttention(code !== 0 && code !== 7);
    }

    return { html, init, onStatus };
})());
