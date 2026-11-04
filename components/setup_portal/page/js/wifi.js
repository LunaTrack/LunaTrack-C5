(() => {
    'use strict';

    const TX_MIN = 2;
    const TEST_POLL_MS = 1000;
    const TEST_GIVE_UP_MS = 40000;

    // The band as the device stores it: 0 is 5 GHz, 1 is 2.4 GHz, 2 is both.
    const BAND_FIVE = 0;
    const BAND_TWO = 1;
    const BAND_BOTH = 2;

    const BAND_NAMES = ['5 GHz', '2.4 GHz', 'both bands'];

    // The most the radio holds on a band. Both can land on 5 GHz, so it has that limit.
    const TX_MAX_FIVE = 18;
    const TX_MAX_TWO = 19;

    // Reasons from the test that mean the network was found but refused us.
    const WRONG_PASSWORD = [2, 15, 202, 203, 204];
    const NOT_FOUND = 201;

    const HTML = `
<div class="cols">
<section class="panel">
<div class="panel-head">
<h2>Networks</h2>
<button class="btn" type="button" id="wifi-scan">Scan again</button>
</div>
<p class="hint" id="wifi-scan-hint" hidden></p>
<ul class="nets" id="wifi-nets"></ul>
</section>

<section class="panel">
<h2>Connect</h2>
<div class="field">
<label for="wifi-ssid">Network name</label>
<input id="wifi-ssid" autocomplete="off" autocapitalize="none" spellcheck="false">
<p class="hint bad" id="wifi-ssid-error" hidden></p>
</div>
<div class="field">
<label for="wifi-pw">Password</label>
<div class="input-row">
<input id="wifi-pw" type="password" autocomplete="off" autocapitalize="none" spellcheck="false">
<button class="btn" type="button" id="wifi-pw-toggle">Show</button>
</div>
<p class="hint bad" id="wifi-pw-error" hidden></p>
</div>
<div class="field">
<span class="label" id="wifi-band-label">Band</span>
<div class="seg" role="group" aria-labelledby="wifi-band-label">
<button type="button" id="wifi-band-0">5 GHz</button>
<button type="button" id="wifi-band-1">2.4 GHz</button>
<button type="button" id="wifi-band-2">Both</button>
</div>
</div>
<div class="row flush">
<div class="row-text">
<span id="wifi-tx-label">Transmit power</span>
<p class="hint">Too low and the device can't stay connected. Most homes need the maximum: 18 dBm, or 19 dBm with 2.4 GHz only.</p>
</div>
<div class="stepper" role="group" aria-labelledby="wifi-tx-label">
<button type="button" id="wifi-tx-down" aria-label="Less power">−</button>
<span class="num" id="wifi-tx-value"></span>
<button type="button" id="wifi-tx-up" aria-label="More power">+</button>
</div>
</div>

<div class="notice" id="wifi-running" role="status" hidden><p id="wifi-running-title"></p><p>Your phone may disconnect for a moment and rejoin.</p></div>
<div class="notice ok" id="wifi-ok" role="status" hidden><p id="wifi-ok-text"></p></div>
<div class="notice warn" id="wifi-warn" role="status" hidden>
<p id="wifi-warn-title"></p>
<p id="wifi-warn-body"></p>
<button class="btn" type="button" id="wifi-both">Use both bands</button>
</div>
<div class="notice bad" id="wifi-fail" role="status" hidden><p id="wifi-fail-title"></p><p id="wifi-fail-body">Nothing was saved.</p></div>
<div class="notice bad" id="wifi-save-error" role="alert" hidden><p id="wifi-save-error-text"></p></div>

<div class="btn-row">
<button class="btn" type="button" id="wifi-test">Test connection</button>
<button class="btn primary" type="button" id="wifi-save">Save and restart</button>
</div>
</section>
</div>`;

    const $ = App.$;

    let band = BAND_FIVE;
    let txPower = TX_MAX_FIVE;
    let prefilled = false;
    let scanned = false;
    let scanning = false;
    let saving = false;

    // The rows currently listed, each with the network and its nodes.
    let rows = [];
    let selected = null;

    // Bumped by every test, so that an older one stops polling when a newer one starts.
    let testId = 0;
    let testing = false;
    let testStale = false;
    let testResult = null;

    function saved() {
        const status = App.status();

        return status && status.wifi && status.wifi.stored ? status.wifi : null;
    }

    function keeping() {
        const stored = saved();

        return !!stored && $('wifi-ssid').value === stored.ssid && $('wifi-pw').value === '';
    }

    function byteLength(text) {
        return new TextEncoder().encode(text).length;
    }

    // ---- Networks ----

    function signalLevel(rssi) {
        if (rssi >= -55) return 4;
        if (rssi >= -65) return 3;
        if (rssi >= -75) return 2;
        return 1;
    }

    function networkBand(network) {
        return network.band === '5' ? BAND_FIVE : BAND_TWO;
    }

    function updateBadges() {
        const stored = saved();

        for (const row of rows) row.badge.hidden = !(stored && stored.ssid === row.network.ssid);
    }

    function updatePressed() {
        for (const row of rows) row.button.setAttribute('aria-pressed', String(row.network === selected));
    }

    function buildRow(network) {
        const level = signalLevel(network.rssi);
        const button = App.el('button', 'net');
        const text = App.el('span', 'net-text');
        const name = App.el('span', 'net-name');
        const badge = App.el('span', 'badge moon', 'Saved');
        const meta = network.band + ' GHz, channel ' + network.channel + (network.auth === 'open' ? ', open' : '');
        const bars = App.el('span', 'bars b' + level);

        button.type = 'button';
        button.setAttribute('aria-pressed', 'false');

        name.append(App.el('span', '', network.ssid), badge);
        text.append(name, App.el('span', 'net-meta num', meta));

        bars.setAttribute('role', 'img');
        bars.setAttribute('aria-label', ['Weak', 'Fair', 'Good', 'Strong'][level - 1] + ' signal, ' + network.rssi + ' dBm');
        for (let i = 0; i < 4; i++) bars.append(document.createElement('span'));

        button.append(text, bars);
        button.addEventListener('click', () => pick(network));

        const item = App.el('li');

        item.append(button);
        return { network, item, button, badge };
    }

    function showNetworks(networks) {
        rows = networks.map(buildRow);
        $('wifi-nets').replaceChildren(...rows.map((row) => row.item));

        // The same network is still marked when the list comes back after another scan.
        if (selected) selected = networks.find((n) => n.ssid === selected.ssid && n.channel === selected.channel) || null;

        updateBadges();
        updatePressed();
    }

    function setScanHint(text, bad) {
        const hint = $('wifi-scan-hint');

        hint.textContent = text;
        hint.className = bad ? 'hint bad' : 'hint';
        hint.hidden = !text;
    }

    async function scan() {
        if (scanning) return;

        scanning = true;
        scanned = true;
        $('wifi-scan').disabled = true;
        $('wifi-scan').textContent = 'Scanning…';
        setScanHint('', false);

        try {
            const answer = await App.api('GET', '/api/scan');
            const networks = answer.networks || [];

            showNetworks(networks);
            if (!networks.length) setScanHint('No networks found.', false);
        } catch {
            setScanHint('Couldn\'t scan. Try again.', true);
        }

        scanning = false;
        $('wifi-scan').disabled = false;
        $('wifi-scan').textContent = 'Scan again';
    }

    function pick(network) {
        selected = network;
        $('wifi-ssid').value = network.ssid;
        $('wifi-pw').value = '';
        clearErrors();
        setBand(networkBand(network));
        updatePressed();
        updatePlaceholder();
        resetTest();
    }

    // ---- Fields ----

    function setBand(value) {
        band = value;

        for (let i = 0; i <= BAND_BOTH; i++) $('wifi-band-' + i).setAttribute('aria-pressed', String(i === band));

        setTx(txPower);
    }

    function txMax() {
        return band === BAND_TWO ? TX_MAX_TWO : TX_MAX_FIVE;
    }

    function setTx(value) {
        txPower = Math.min(txMax(), Math.max(TX_MIN, value));

        $('wifi-tx-value').textContent = txPower + ' dBm';
        $('wifi-tx-down').disabled = txPower <= TX_MIN;
        $('wifi-tx-up').disabled = txPower >= txMax();
    }

    function updatePlaceholder() {
        $('wifi-pw').placeholder = keeping() ? 'Unchanged' : '';
    }

    function togglePassword() {
        const input = $('wifi-pw');
        const hide = input.type === 'password';

        input.type = hide ? 'text' : 'password';
        $('wifi-pw-toggle').textContent = hide ? 'Hide' : 'Show';
    }

    function setError(id, text) {
        $(id).textContent = text;
        $(id).hidden = !text;
    }

    function clearErrors() {
        setError('wifi-ssid-error', '');
        setError('wifi-pw-error', '');
        $('wifi-save-error').hidden = true;
    }

    // Returns whether the fields are fit to send, and says why not next to the field.
    function validate() {
        const size = byteLength($('wifi-ssid').value);
        const password = $('wifi-pw').value;
        const hex = /^[0-9a-fA-F]{64}$/.test(password);

        clearErrors();

        let valid = true;

        if (size < 1 || size > 32) {
            setError('wifi-ssid-error', 'The network name must be 1 to 32 characters.');
            valid = false;
        }

        if (password && !hex && (password.length < 8 || password.length > 63)) {
            setError('wifi-pw-error', 'The password must be 8 to 63 characters.');
            valid = false;
        }

        return valid;
    }

    function fields() {
        const keep = keeping();
        const form = {
            ssid: $('wifi-ssid').value,
            password: $('wifi-pw').value,
            tx_power: String(txPower),
        };

        if (keep) form.keep_password = '1';
        return form;
    }

    // ---- Test ----

    function showResult(which) {
        for (const id of ['wifi-running', 'wifi-ok', 'wifi-warn', 'wifi-fail']) $(id).hidden = id !== which;
    }

    // Any change to the name, password or band makes an old result meaningless. A
    // test that is still running cannot be called back, so its answer is dropped.
    function resetTest() {
        testResult = null;
        $('wifi-save-error').hidden = true;

        if (testing) {
            testStale = true;
            return;
        }

        showResult('');
    }

    function showFailure(title) {
        $('wifi-fail-title').textContent = title;
        $('wifi-fail-body').hidden = false;
        showResult('wifi-fail');
    }

    function showConnected(result) {
        const connectedBand = result.channel > 14 ? BAND_FIVE : BAND_TWO;
        const bandText = BAND_NAMES[connectedBand];
        const where = 'on ' + bandText + ', channel ' + result.channel;

        testResult = { band: connectedBand, channel: result.channel, address: result.address };

        if (band !== BAND_BOTH && band !== connectedBand) {
            $('wifi-warn-title').textContent = 'Connected, but ' + where + '.';
            $('wifi-warn-body').textContent = 'You chose ' + BAND_NAMES[band] + ' only, so the device won\'t connect to this network after it restarts.';
            showResult('wifi-warn');
            return;
        }

        $('wifi-ok-text').textContent = 'Connected ' + where + (result.address ? ' (IP ' + result.address + ').' : '.');
        showResult('wifi-ok');
    }

    function finishTest(result) {
        testing = false;
        $('wifi-test').disabled = false;

        if (testStale) {
            testStale = false;
            showResult('');
            return;
        }

        if (result.state === 'connected') {
            showConnected(result);
        } else if (WRONG_PASSWORD.includes(result.reason)) {
            showFailure('Couldn\'t connect. Check the password.');
        } else if (result.reason === NOT_FOUND) {
            showFailure('Couldn\'t find this network.');
        } else {
            showFailure('Couldn\'t connect.');
        }
    }

    function giveUp(message) {
        testing = false;
        testStale = false;
        $('wifi-test').disabled = false;

        // The cause is the device, not the network, so there is no "nothing was saved".
        $('wifi-fail-title').textContent = message;
        $('wifi-fail-body').hidden = true;
        showResult('wifi-fail');
    }

    async function pollTest(id, deadline) {
        // The radio moves during a test, so a missed answer is not a failure yet.
        await new Promise((resolve) => setTimeout(resolve, TEST_POLL_MS));

        if (id !== testId || App.stopped()) return;

        try {
            const result = await App.api('GET', '/api/wifi/test', null, { quiet: true });

            if (id !== testId || App.stopped()) return;
            if (result.state === 'connected' || result.state === 'failed') {
                finishTest(result);
                return;
            }
        } catch {
            if (id !== testId || App.stopped()) return;
        }

        if (Date.now() > deadline) {
            giveUp('The device didn\'t answer. Try again.');
            return;
        }

        pollTest(id, deadline);
    }

    async function runTest() {
        if (testing || !validate()) return;

        const id = ++testId;

        testing = true;
        testStale = false;
        testResult = null;
        $('wifi-test').disabled = true;
        $('wifi-running-title').textContent = 'Testing ' + $('wifi-ssid').value + '…';
        showResult('wifi-running');

        try {
            await App.api('POST', '/api/wifi/test', fields());
        } catch (error) {
            if (id !== testId) return;

            giveUp(error.status === 409 ? 'A test is already running.' : error.message);
            return;
        }

        pollTest(id, Date.now() + TEST_GIVE_UP_MS);
    }

    function useBoth() {
        setBand(BAND_BOTH);

        // The test result still holds, and now it fits the choice.
        if (testResult) showConnected({ channel: testResult.channel, address: testResult.address });
    }

    // ---- Save ----

    async function save() {
        if (saving || !validate()) return;

        const form = fields();

        form.band = String(band);

        saving = true;
        $('wifi-save').disabled = true;

        try {
            await App.api('POST', '/api/wifi', form);
        } catch (error) {
            saving = false;
            $('wifi-save').disabled = false;
            $('wifi-save-error-text').textContent = error.message;
            $('wifi-save-error').hidden = false;
            return;
        }

        App.finish('wifi', form.ssid);
    }

    // ---- Section ----

    function init() {
        $('wifi-scan').addEventListener('click', scan);
        $('wifi-pw-toggle').addEventListener('click', togglePassword);
        $('wifi-test').addEventListener('click', runTest);
        $('wifi-save').addEventListener('click', save);
        $('wifi-both').addEventListener('click', useBoth);

        $('wifi-ssid').addEventListener('input', () => {
            selected = null;
            updatePressed();
            updatePlaceholder();
            setError('wifi-ssid-error', '');
            resetTest();
        });

        $('wifi-pw').addEventListener('input', () => {
            updatePlaceholder();
            setError('wifi-pw-error', '');
            resetTest();
        });

        for (let i = 0; i <= BAND_BOTH; i++) {
            $('wifi-band-' + i).addEventListener('click', () => {
                if (band === i) return;

                setBand(i);
                resetTest();
            });
        }

        $('wifi-tx-down').addEventListener('click', () => setTx(txPower - 1));
        $('wifi-tx-up').addEventListener('click', () => setTx(txPower + 1));

        setBand(band);
        setTx(txPower);
    }

    function onStatus(status) {
        if (!prefilled) {
            prefilled = true;

            if (status.wifi) {
                $('wifi-ssid').value = status.wifi.ssid || '';
                setBand(status.wifi.band);
                setTx(status.wifi.tx_power);
            }
        }

        updateBadges();
        updatePlaceholder();
    }

    function onShow() {
        if (!scanned) scan();
    }

    App.section('wifi', { html: HTML, init, onStatus, onShow });
})();
