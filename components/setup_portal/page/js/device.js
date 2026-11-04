// Device tab: the name, the device key, the paired PCs, and restart and reset.
App.section('device', (() => {
    'use strict';

    const NAME_RULE = /^[\x20-\x7e]{1,32}$/;
    const MAX_SESSIONS = 8;
    const COPIED_MS = 2000;
    const SAVED_MS = 2500;

    const SHEETS = {
        reset: {
            title: 'Factory reset?',
            points: [
                'Erases the Wi-Fi settings, so the device comes back in setup mode.',
                'Every paired PC has to pair again.',
                'Camera and device settings go back to their defaults.',
                'The device key stays.',
            ],
            confirm: 'Erase and restart',
            tone: 'danger',
        },
        key: {
            title: 'Make a new device key?',
            points: [
                'Every paired PC has to pair again with the new key.',
                'This setup network\'s password changes to the new key at the next restart.',
                'Your phone stays connected until then.',
            ],
            confirm: 'Make a new key',
            tone: 'danger',
        },
        capture: {
            title: 'Reset camera settings?',
            points: [
                'Camera, exposure and LED settings go back to their defaults.',
                'They apply at the next restart.',
                'Wi-Fi, paired PCs and the device key stay.',
            ],
            confirm: 'Reset settings',
            tone: 'danger',
        },
        revokeAll: {
            title: 'Remove all paired PCs?',
            points: [
                'Every PC has to pair again with the device key.',
                'The device key stays. To lock out someone who knows it, make a new key instead.',
            ],
            confirm: 'Remove all',
            tone: 'danger',
        },
    };

    const html = `
<div class="cols">
    <div class="stack">
        <section class="panel">
            <h2>Name</h2>
            <div class="field">
                <label for="device-name">Device name</label>
                <div class="input-row">
                    <input id="device-name" maxlength="32" autocomplete="off">
                    <button id="device-name-save" class="btn" type="button">Save</button>
                </div>
                <p id="device-name-error" class="hint bad" role="alert" hidden></p>
                <p class="hint">The PC lists the device under this name. Leave it empty for the default.</p>
            </div>
        </section>

        <section class="panel">
            <h2>Device key</h2>
            <p class="hint">The password of this setup network, and what a PC asks for when pairing.</p>
            <code id="device-key-well" class="well mono" hidden></code>
            <p id="device-key-warn" class="hint warn" hidden>Write it down now. Paired PCs must pair again with this key.</p>
            <p id="device-key-note" class="hint" role="status" hidden></p>
            <p id="device-key-error" class="hint bad" role="alert" hidden></p>
            <div class="btn-row">
                <button id="device-key-toggle" class="btn" type="button">Show key</button>
                <button id="device-key-copy" class="btn" type="button" hidden>Copy</button>
                <button id="device-key-new" class="btn danger" type="button">New key</button>
            </div>
        </section>

        <section class="panel">
            <div class="panel-head">
                <h2>Paired PCs</h2>
                <span id="device-count" class="hint num">0 of ${MAX_SESSIONS}</span>
            </div>
            <p class="hint">PCs that can connect without the device key. Up to ${MAX_SESSIONS}; when a ninth pairs, the one unused longest is removed.</p>
            <div id="device-list" class="rows" hidden></div>
            <div id="device-remove-all-row" class="btn-row" hidden>
                <button id="device-remove-all" class="btn danger" type="button">Remove all</button>
            </div>
            <p id="device-empty" class="hint" hidden>No PC is paired.</p>
            <p id="device-sessions-error" class="hint bad" role="alert" hidden></p>
        </section>
    </div>

    <section class="panel">
        <h2>Restart and reset</h2>
        <div class="rows">
            <div class="row">
                <div class="row-text">
                    <span>Restart normally</span>
                    <p class="hint">Leaves setup and connects to the saved Wi-Fi.</p>
                </div>
                <button id="device-restart" class="btn" type="button">Restart</button>
            </div>
            <div class="row">
                <div class="row-text">
                    <span>Reset camera settings</span>
                    <p class="hint">Back to the default camera, exposure and LED settings. Wi-Fi and paired PCs stay.</p>
                    <p id="device-capture-done" class="hint ok" role="status" hidden>Done. The defaults apply at the next restart.</p>
                </div>
                <button id="device-capture" class="btn" type="button">Reset</button>
            </div>
            <div class="row">
                <div class="row-text">
                    <span>Factory reset</span>
                    <p class="hint">Erases Wi-Fi, paired PCs and all settings. The device key stays.</p>
                </div>
                <button id="device-reset" class="btn danger" type="button">Factory reset</button>
            </div>
        </div>
        <p id="device-danger-error" class="notice bad" role="alert" hidden></p>
    </section>
</div>`;

    let nameInput;
    let nameSave;
    let nameError;
    let keyWell;
    let keyWarn;
    let keyNote;
    let keyError;
    let keyToggle;
    let keyCopy;
    let keyNew;
    let count;
    let list;
    let removeAllRow;
    let removeAll;
    let empty;
    let sessionsError;
    let restartButton;
    let captureButton;
    let captureDone;
    let resetButton;
    let dangerError;

    let prefilled = false;
    let nameEdited = false;
    let keyShown = false;
    let copiedTimer = null;
    let savedTimer = null;
    let sessionsSeq = 0;

    function show(node, message) {
        node.textContent = message;
        node.hidden = false;
    }

    function hide(node) {
        node.hidden = true;
        node.textContent = '';
    }

    // Keeps a button from being pressed twice while its request runs. Its label
    // and size stay as they are.
    async function guarded(button, action) {
        button.disabled = true;

        try {
            return await action();
        } finally {
            button.disabled = false;
        }
    }

    function shortId(id) {
        return String(id).slice(0, 8);
    }

    // ---- Name ----

    function setNameSaved(saved) {
        clearTimeout(savedTimer);
        nameSave.textContent = saved ? 'Saved' : 'Save';
        if (saved) savedTimer = setTimeout(() => setNameSaved(false), SAVED_MS);
    }

    async function saveName() {
        const value = nameInput.value;

        hide(nameError);

        if (value !== '' && !NAME_RULE.test(value)) {
            show(nameError, 'Use up to 32 letters, numbers and common symbols.');
            return;
        }

        await guarded(nameSave, async () => {
            try {
                const result = await App.api('POST', '/api/device', { name: value });

                prefilled = true;

                // Only when the field is still what was sent, so that nothing typed
                // while waiting is lost.
                if (nameInput.value === value) {
                    nameInput.value = result.name;
                    nameEdited = false;
                    setNameSaved(true);
                }
            } catch (error) {
                show(nameError, error.message);
                return;
            }

            try {
                await App.refresh();
            } catch {
                // The next poll brings the new name to the title bar.
            }
        });
    }

    // ---- Device key ----

    function showKey(key, fresh) {
        keyShown = true;
        keyWell.textContent = key;
        keyWell.classList.toggle('fresh', fresh);
        keyWell.hidden = false;
        keyWarn.hidden = !fresh;
        keyCopy.hidden = false;
        keyToggle.textContent = 'Hide key';
        hide(keyNote);
    }

    function hideKey() {
        keyShown = false;
        keyWell.textContent = '';
        keyWell.classList.remove('fresh');
        keyWell.hidden = true;
        keyWarn.hidden = true;
        keyCopy.hidden = true;
        keyToggle.textContent = 'Show key';
        hide(keyNote);
        resetCopyLabel();
    }

    function resetCopyLabel() {
        clearTimeout(copiedTimer);
        copiedTimer = null;
        keyCopy.textContent = 'Copy';
    }

    async function toggleKey() {
        hide(keyError);

        if (keyShown) {
            hideKey();
            return;
        }

        await guarded(keyToggle, async () => {
            try {
                const result = await App.api('GET', '/api/key');

                showKey(result.key, false);
            } catch (error) {
                show(keyError, error.message);
            }
        });
    }

    function selectKey() {
        const range = document.createRange();
        const selection = window.getSelection();

        range.selectNodeContents(keyWell);
        selection.removeAllRanges();
        selection.addRange(range);
    }

    // Clipboard access exists only on secure pages, and the device is served
    // over plain HTTP, so selecting and copying is the usual way here.
    async function copyText(text) {
        if (window.isSecureContext && navigator.clipboard) {
            try {
                await navigator.clipboard.writeText(text);
                return true;
            } catch {
                // Falls through to selecting the text.
            }
        }

        selectKey();

        try {
            return document.execCommand('copy');
        } catch {
            return false;
        }
    }

    async function copyKey() {
        hide(keyNote);

        const copied = await copyText(keyWell.textContent);

        if (!copied) {
            selectKey();
            show(keyNote, 'Selected. Copy it manually.');
            return;
        }

        keyCopy.textContent = 'Copied';
        clearTimeout(copiedTimer);
        copiedTimer = setTimeout(resetCopyLabel, COPIED_MS);
    }

    async function askKey() {
        hide(keyError);

        if (!(await App.confirm(SHEETS.key))) return;

        await guarded(keyNew, async () => {
            try {
                const result = await App.api('POST', '/api/key', { confirm: 'regenerate' });

                showKey(result.key, true);
            } catch (error) {
                show(keyError, error.message);
                return;
            }

            await loadSessions();
        });
    }

    // ---- Paired PCs ----

    function sessionName(session) {
        return session.pc_name || 'unknown PC ' + shortId(session.id);
    }

    function usedText(index, total) {
        if (index === 0) return 'Used most recently';
        if (index === total - 1) return 'Unused longest';
        return 'Used earlier';
    }

    function sessionRow(session, index, total) {
        const row = App.el('div', 'row');
        const text = App.el('div', 'row-text');
        const note = App.el('p', 'hint', usedText(index, total) + ', ');
        const button = App.el('button', 'btn', 'Remove');

        note.append(App.el('span', 'mono', shortId(session.id)));
        text.append(App.el('span', '', session.pc_name || 'Unknown'), note);

        button.type = 'button';
        button.setAttribute('aria-label', 'Remove ' + sessionName(session));
        button.addEventListener('click', () => askRemove(session, button));

        row.append(text, button);
        return row;
    }

    function renderSessions(sessions) {
        const any = sessions.length > 0;

        count.textContent = sessions.length + ' of ' + MAX_SESSIONS;
        list.replaceChildren(...sessions.map((session, index) => sessionRow(session, index, sessions.length)));
        list.hidden = !any;
        removeAllRow.hidden = !any;
        empty.hidden = any;
    }

    // An answer that arrives after a newer request was sent is stale and dropped.
    async function loadSessions() {
        const seq = ++sessionsSeq;

        try {
            const result = await App.api('GET', '/api/sessions');

            if (seq !== sessionsSeq) return;

            hide(sessionsError);
            renderSessions(result.sessions);
        } catch (error) {
            if (seq !== sessionsSeq) return;

            show(sessionsError, error.message);
        }
    }

    async function removeSessions(button, fields) {
        hide(sessionsError);

        await guarded(button, async () => {
            try {
                await App.api('POST', '/api/sessions/remove', fields);
            } catch (error) {
                show(sessionsError, error.message);
                return;
            }

            await loadSessions();
        });
    }

    async function askRemove(session, button) {
        const agreed = await App.confirm({
            title: 'Remove ' + sessionName(session) + '?',
            points: ['It has to pair again with the device key.', 'Other PCs stay paired.'],
            confirm: 'Remove',
            tone: 'danger',
        });

        if (agreed) await removeSessions(button, { id: session.id });
    }

    async function askRemoveAll() {
        if (await App.confirm(SHEETS.revokeAll)) await removeSessions(removeAll, { all: '1' });
    }

    // ---- Restart and reset ----

    async function restartNow() {
        hide(dangerError);

        await guarded(restartButton, async () => {
            try {
                await App.restart();
            } catch (error) {
                show(dangerError, error.message);
            }
        });
    }

    // Also called from the Status tab. Resolves with whether the settings were
    // reset. A failure is shown here, so the Device tab opens to make it visible.
    async function askCapture() {
        hide(dangerError);
        captureDone.hidden = true;

        if (!(await App.confirm(SHEETS.capture))) return false;

        return guarded(captureButton, async () => {
            try {
                await App.api('POST', '/api/capture/reset', { confirm: 'reset' });
            } catch (error) {
                show(dangerError, error.message);
                if (captureButton.closest('[hidden]')) App.go('device');
                return false;
            }

            captureDone.hidden = false;
            return true;
        });
    }

    async function askReset() {
        hide(dangerError);

        if (!(await App.confirm(SHEETS.reset))) return;

        await guarded(resetButton, async () => {
            try {
                await App.api('POST', '/api/factory_reset', { confirm: 'reset' });
            } catch (error) {
                show(dangerError, error.message);
                return;
            }

            App.finish('reset');
        });
    }

    // ---- Section ----

    function init(root) {
        const $ = (id) => root.querySelector('#device-' + id);

        nameInput = $('name');
        nameSave = $('name-save');
        nameError = $('name-error');
        keyWell = $('key-well');
        keyWarn = $('key-warn');
        keyNote = $('key-note');
        keyError = $('key-error');
        keyToggle = $('key-toggle');
        keyCopy = $('key-copy');
        keyNew = $('key-new');
        count = $('count');
        list = $('list');
        removeAllRow = $('remove-all-row');
        removeAll = $('remove-all');
        empty = $('empty');
        sessionsError = $('sessions-error');
        restartButton = $('restart');
        captureButton = $('capture');
        captureDone = $('capture-done');
        resetButton = $('reset');
        dangerError = $('danger-error');

        nameInput.addEventListener('input', () => {
            nameEdited = true;
            setNameSaved(false);
            hide(nameError);
        });
        nameInput.addEventListener('keydown', (event) => {
            if (event.key === 'Enter') saveName();
        });
        nameSave.addEventListener('click', saveName);

        keyToggle.addEventListener('click', toggleKey);
        keyCopy.addEventListener('click', copyKey);
        keyNew.addEventListener('click', askKey);

        removeAll.addEventListener('click', askRemoveAll);

        restartButton.addEventListener('click', restartNow);
        captureButton.addEventListener('click', askCapture);
        resetButton.addEventListener('click', askReset);

        loadSessions();
    }

    // The field is filled once, so that the poll never overwrites what is typed.
    function onStatus(status) {
        if (prefilled) return;

        if (!nameEdited && typeof status.device_name === 'string') nameInput.value = status.device_name;
        prefilled = true;
    }

    function onShow() {
        loadSessions();
    }

    return { html, init, onStatus, onShow, askCapture };
})());
