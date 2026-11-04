(() => {
    'use strict';

    // A firmware image starts with an ESP image header; the app descriptor that
    // follows it carries the magic word, the version string and the hash of the
    // build.
    const HEADER_BYTES = 208;
    const IMAGE_MAGIC = 0xe9;
    const APP_MAGIC = 0xabcd5432;
    const APP_MAGIC_OFFSET = 32;
    const VERSION_OFFSET = 48;
    const VERSION_BYTES = 32;
    const HASH_OFFSET = 176;
    const HASH_BYTES = 4;
    // The device cuts the version so that the dot and the hash fit in 32 bytes.
    const IDENTITY_VERSION_BYTES = 23;

    const NOT_AVAILABLE = 'Not available';

    const UPLOAD_ERRORS = {
        'image does not fit': 'This file is too big for the device.',
        'invalid image': 'The device says this isn\'t valid firmware.',
        'upload incomplete': 'The file didn\'t arrive complete. Try again.',
        'upload running': 'Another upload is running.',
        'flash error': 'Couldn\'t write to the device\'s storage.',
    };

    const ON_TRIAL_ERROR = 'The new firmware is still running its self-test. Restart, then upload again.';

    const html = `
<div class="cols">
<section class="panel">
<h2>Update firmware</h2>
<div class="notice warn" id="update-trial" role="status" hidden>
<p>The new firmware is still running its self-test.</p>
<p>Restart to go back to the previous firmware, then upload again.</p>
<button class="btn" id="update-trial-restart" type="button">Restart</button>
</div>
<input id="update-input" type="file" accept=".bin" hidden>
<button class="btn" id="update-choose" type="button">Choose a firmware file (.bin)</button>
<div class="file" id="update-file" hidden>
<span id="update-file-name"></span>
<span class="hint">This file: <span class="mono" id="update-file-version"></span></span>
<span class="hint">Installed: <span class="mono" id="update-file-installed"></span></span>
</div>
<div class="notice warn" id="update-older" role="status" hidden><p>This file is older than the installed firmware.</p><p>Upload it only if you mean to go back.</p></div>
<div class="notice warn" id="update-same" role="status" hidden><p>This firmware is already installed.</p></div>
<div class="notice bad" id="update-wrong" role="status" hidden><p>This file isn't firmware for this device.</p><p>Choose the firmware file for LunaTrack.</p></div>
<div class="notice bad" id="update-error" role="status" hidden><p id="update-error-text"></p></div>
<div class="progress" id="update-progress" role="status" hidden>
<span class="hint num" id="update-progress-text"></span>
<div class="meter"><div class="meter-fill" id="update-meter"></div></div>
</div>
<div class="notice ok" id="update-uploaded" role="status" hidden><p>Uploaded. Restart to start using it.</p><p>The device then runs a self-test for up to a minute. If it fails, the previous firmware comes back on its own.</p></div>
<button class="btn primary" id="update-restart-now" type="button" hidden>Restart now</button>
<button class="btn primary" id="update-upload" type="button" hidden>Upload</button>
</section>

<section class="panel">
<h2>Device information</h2>
<dl>
<dt>Last update</dt><dd id="update-last"></dd>
<dt>C5 firmware</dt><dd class="mono" id="update-c5"></dd>
<dt>AG32 firmware</dt><dd class="mono" id="update-ag32"></dd>
<dt>Bitstream</dt><dd class="mono" id="update-bitstream"></dd>
<dt>Camera chips</dt><dd class="mono" id="update-chips"></dd>
<dt>Setup reason</dt><dd id="update-reason"></dd>
<dt>Faults recorded</dt><dd class="num" id="update-faults"></dd>
<dt>Boots without a healthy run</dt><dd class="num" id="update-boots"></dd>
</dl>
<p class="hint">One file updates everything.</p>
</section>
</div>`;

    let file = null;
    let fileVersion = '';
    // 'wrong', 'same', 'older' or 'ok' once a file is chosen.
    let check = null;
    let uploading = false;
    let uploaded = false;
    let restarting = false;
    let onTrial = false;

    const $ = App.$;

    // ---- File check ----

    function sizeText(bytes) {
        if (bytes >= 1024 * 1024) return (bytes / (1024 * 1024)).toFixed(2) + ' MB';
        return Math.max(1, Math.round(bytes / 1024)) + ' KB';
    }

    // Returns the identity if the header looks like firmware for this device, or
    // null. It has the same form as c5_version: the version, a dot and the first
    // 8 hexadecimal digits of the hash.
    function readIdentity(buffer, size) {
        if (size <= HEADER_BYTES || buffer.byteLength < HEADER_BYTES) return null;

        const view = new DataView(buffer);

        if (view.getUint8(0) !== IMAGE_MAGIC) return null;
        if (view.getUint32(APP_MAGIC_OFFSET, true) !== APP_MAGIC) return null;

        const bytes = new Uint8Array(buffer, VERSION_OFFSET, VERSION_BYTES);
        const end = bytes.indexOf(0);
        let text = '';

        for (const byte of bytes.subarray(0, Math.min(end < 0 ? VERSION_BYTES : end, IDENTITY_VERSION_BYTES))) {
            text += String.fromCharCode(byte);
        }

        const hash = Array.from(new Uint8Array(buffer, HASH_OFFSET, HASH_BYTES), (byte) => byte.toString(16).padStart(2, '0'));

        return text + '.' + hash.join('');
    }

    // Compares the dotted numbers of two identities, before any '+' and without
    // the hash. Returns -1, 0 or 1, or null when either side is not made of numbers.
    function compareVersions(a, b) {
        const parse = (text) => text.replace(/\.[0-9a-f]{8}$/, '').split('+')[0].split('.').map((part) => (/^\d+$/.test(part) ? Number(part) : NaN));
        const left = parse(a);
        const right = parse(b);

        if (left.some(Number.isNaN) || right.some(Number.isNaN)) return null;

        for (let i = 0; i < Math.max(left.length, right.length); i++) {
            const x = left[i] || 0;
            const y = right[i] || 0;

            if (x !== y) return x < y ? -1 : 1;
        }
        return 0;
    }

    function classify() {
        const status = App.status();
        const installed = status ? status.c5_version : '';

        if (fileVersion === null) return 'wrong';
        if (!installed) return 'ok';
        if (fileVersion === installed) return 'same';
        return compareVersions(fileVersion, installed) === -1 ? 'older' : 'ok';
    }

    // ---- View ----

    function showError(message) {
        $('update-error-text').textContent = message;
        $('update-error').hidden = !message;
    }

    function render() {
        const status = App.status();
        const hasFile = file !== null;

        $('update-trial').hidden = !onTrial;
        $('update-choose').disabled = onTrial || uploading || restarting;
        $('update-choose').textContent = hasFile ? 'Choose another file' : 'Choose a firmware file (.bin)';

        $('update-file').hidden = !hasFile || check === 'wrong';
        $('update-older').hidden = check !== 'older';
        $('update-same').hidden = check !== 'same';
        $('update-wrong').hidden = check !== 'wrong';

        if (hasFile) {
            $('update-file-name').textContent = file.name + ', ' + sizeText(file.size);
            $('update-file-version').textContent = fileVersion || NOT_AVAILABLE;
            $('update-file-installed').textContent = (status && status.c5_version) || NOT_AVAILABLE;
        }

        $('update-progress').hidden = !uploading;
        $('update-uploaded').hidden = !uploaded;
        $('update-restart-now').hidden = !uploaded;
        $('update-restart-now').disabled = restarting;

        const offered = hasFile && check !== 'wrong' && !uploading && !uploaded;

        $('update-upload').hidden = !offered;
        $('update-upload').disabled = onTrial || restarting;
    }

    function setProgress(loaded, total) {
        const percent = total > 0 ? Math.min(100, Math.floor((loaded / total) * 100)) : 0;

        $('update-progress-text').textContent = (loaded >= total ? 'Checking ' : 'Uploading ') + percent + '%';
        $('update-meter').style.width = percent + '%';
    }

    // ---- Actions ----

    async function choose(picked) {
        file = picked;
        uploaded = false;
        showError('');

        // Shown as a wrong file until the header proves otherwise.
        fileVersion = null;
        check = 'wrong';
        render();

        try {
            const buffer = await picked.slice(0, HEADER_BYTES).arrayBuffer();

            if (file !== picked) return;
            fileVersion = readIdentity(buffer, picked.size);
        } catch {
            fileVersion = null;
        }

        check = classify();
        render();
    }

    function uploadErrorText(request) {
        if (request.status === 0) return 'The connection was lost during the upload. Try again.';

        let message = '';

        try {
            message = JSON.parse(request.responseText).error || '';
        } catch {
            // An answer without JSON falls through to the general wording.
        }

        if (UPLOAD_ERRORS[message]) return UPLOAD_ERRORS[message];
        if (message.startsWith('running firmware is on trial')) return ON_TRIAL_ERROR;
        return 'The upload failed. Try again.';
    }

    function upload() {
        if (!file || uploading) return;

        const request = new XMLHttpRequest();

        uploading = true;
        uploaded = false;
        showError('');
        setProgress(0, file.size);
        render();

        request.upload.onprogress = (event) => {
            if (event.lengthComputable) setProgress(event.loaded, event.total);
        };

        request.onload = () => {
            uploading = false;

            if (request.status >= 200 && request.status < 300) uploaded = true;
            else showError(uploadErrorText(request));

            render();
            // The device now holds a pending image; status says so.
            App.refresh().catch(() => {});
        };

        request.onerror = () => {
            uploading = false;
            showError(uploadErrorText(request));
            render();
        };

        request.open('POST', '/api/firmware');
        request.setRequestHeader('Content-Type', 'application/octet-stream');
        request.send(file);
    }

    async function restart(kind) {
        restarting = true;
        showError('');
        render();

        try {
            await App.restart(kind);
        } catch (error) {
            restarting = false;
            showError(error.message);
            render();
        }
    }

    // ---- Device information ----

    function lastUpdateText(update) {
        if (update.trial) return 'Running its self-test';
        if (update.rolled_back) return 'Didn\'t work: ' + App.updateWhy(update.error, update.detail);
        return 'No problems';
    }

    function chipsText(cameras) {
        const chips = (cameras || []).map((camera) => '0x' + camera.chip_id.toString(16).padStart(2, '0'));

        return chips.length ? chips.join(', ') : NOT_AVAILABLE;
    }

    function onStatus(status) {
        const ag32 = status.ag32 || {};
        const update = status.update || {};
        const fault = status.fault || {};

        onTrial = Boolean(update.trial);

        $('update-last').textContent = lastUpdateText(update);
        $('update-c5').textContent = status.c5_version || NOT_AVAILABLE;
        $('update-ag32').textContent = ag32.version || NOT_AVAILABLE;
        $('update-bitstream').textContent = ag32.bitstream || NOT_AVAILABLE;
        $('update-chips').textContent = chipsText(ag32.cameras);
        $('update-reason').textContent = App.faultText(fault.code);
        $('update-faults').textContent = fault.total;
        $('update-boots').textContent = status.boots;

        // The installed version may arrive after the file was chosen.
        if (file && fileVersion !== null && !uploading && !uploaded) check = classify();

        render();
    }

    function init() {
        $('update-choose').addEventListener('click', () => $('update-input').click());

        $('update-input').addEventListener('change', (event) => {
            const picked = event.target.files[0];

            // Without this, choosing the same file again would not fire a change.
            event.target.value = '';
            if (picked) choose(picked);
        });

        $('update-upload').addEventListener('click', upload);
        $('update-trial-restart').addEventListener('click', () => restart('restart'));
        $('update-restart-now').addEventListener('click', () => restart('update'));
    }

    App.section('update', { html, init, onStatus });
})();
