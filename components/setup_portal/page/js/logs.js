App.section('logs', (() => {
    'use strict';

    const LIVE_MS = 2000;
    const CATCH_UP_MS = 200;
    const PAGE_LINES = 32;
    const MAX_ROWS = 500;

    // status.logs.flags
    const ARMED = 1;
    const RECORDING = 2;
    const SAVED = 4;
    const FULL = 8;
    const ERASING = 16;

    const LEVEL_CLASS = ['e', 'w', '', 'd'];

    const html = `
<div class="split">
    <section class="panel split-wide">
        <div class="panel-head">
            <h2>Live log</h2>
            <button class="btn" id="logs-pause" type="button">Pause</button>
        </div>
        <div class="log" role="log" aria-live="off">
            <div class="log-lines" id="logs-lines"></div>
        </div>
    </section>

    <section class="panel split-side">
        <h2>Saved logs</h2>
        <p class="hint" id="logs-state">No saved recording.</p>
        <p class="hint bad" id="logs-error" hidden></p>
        <div class="rows">
            <div class="row">
                <div class="row-text">
                    <span>Download</span>
                    <p class="hint">Saves all logs as a text file, useful when asking for help.</p>
                </div>
                <a class="btn" id="logs-download" href="/logs.txt" download>Download</a>
            </div>
            <div class="row">
                <div class="row-text">
                    <span>Record the next startup</span>
                    <p class="hint">Saves the full log, even through a power cut.</p>
                </div>
                <button class="btn" id="logs-record" type="button">Record</button>
            </div>
            <div class="row">
                <div class="row-text">
                    <span>Clear saved logs</span>
                    <p class="hint">Erases saved error history and recordings.</p>
                </div>
                <button class="btn" id="logs-clear" type="button">Clear</button>
            </div>
        </div>
    </section>
</div>`;

    let cursor = null;
    let paused = false;
    let flags = 0;
    let busy = false;

    // After a clear, the state line says so until a new recording shows up.
    // clearing waits for the erase to finish before that message is trusted.
    let cleared = false;
    let clearing = false;

    function stateText() {
        if (flags & RECORDING) return 'This startup is being recorded.';
        if (flags & ERASING) return 'Erasing the saved recording…';
        if (flags & ARMED) return 'The next startup will be recorded.';
        if (flags & SAVED) return 'A recording is saved.' + (flags & FULL ? ' It ran out of space.' : '');
        return cleared && !clearing ? 'Saved logs cleared.' : 'No saved recording.';
    }

    function render() {
        if (clearing && !(flags & (SAVED | ERASING))) clearing = false;
        if (cleared && !clearing && flags & (ARMED | RECORDING | SAVED)) cleared = false;

        App.$('logs-state').textContent = stateText();

        const record = App.$('logs-record');

        record.textContent = flags & ARMED ? 'Cancel' : 'Record';
        record.disabled = busy || !!(flags & RECORDING);
        App.$('logs-clear').disabled = busy || !!(flags & RECORDING);
    }

    function showError(message) {
        const node = App.$('logs-error');

        node.textContent = message || '';
        node.hidden = !message;
    }

    function appendLines(data) {
        const box = App.$('logs-lines');
        const rows = document.createDocumentFragment();

        if (data.skipped > 0) rows.append(App.el('div', 'ln skipped', '… ' + data.skipped + ' lines skipped'));

        for (const line of data.lines) {
            const row = App.el('div', ('ln ' + (LEVEL_CLASS[line.level] || '')).trim());

            row.append(
                App.el('span', 'ln-t', (line.t / 1000).toFixed(1)),
                App.el('span', 'ln-s', line.src),
                document.createTextNode(line.text),
            );
            rows.append(row);
        }

        box.append(rows);

        while (box.childElementCount > MAX_ROWS) box.firstElementChild.remove();
    }

    async function poll() {
        if (App.stopped()) return;

        let delay = LIVE_MS;

        if (!paused) {
            try {
                const path = cursor === null ? '/api/logs' : '/api/logs?cursor=' + cursor;
                const data = await App.api('GET', path);

                cursor = data.next;
                appendLines(data);
                if (data.lines.length >= PAGE_LINES) delay = CATCH_UP_MS;
            } catch {
                // The banner says so; the next poll tries again.
            }
        }

        setTimeout(poll, delay);
    }

    async function act(path, fields) {
        busy = true;
        showError('');
        render();

        try {
            await App.api('POST', path, fields);
            await App.refresh();
            return true;
        } catch (error) {
            showError(error.message);
            return false;
        } finally {
            busy = false;
            render();
        }
    }

    async function onRecord() {
        if (flags & ARMED) {
            await act('/api/logs/record', { arm: 0 });
            return;
        }

        const agreed = await App.confirm({
            title: 'Record the next startup?',
            points: ['Replaces any earlier recording.', 'Recording starts at the next restart.'],
            confirm: 'Record next startup',
            tone: 'primary',
        });

        if (agreed) await act('/api/logs/record', { arm: 1 });
    }

    async function onClear() {
        const agreed = await App.confirm({
            title: 'Clear saved logs?',
            points: ['Erases saved error history and recordings.', 'The live log keeps running.'],
            confirm: 'Clear logs',
            tone: 'danger',
        });

        if (!agreed) return;

        // Set before the request, so the status that act() fetches already sees it.
        cleared = true;
        clearing = true;

        if (!(await act('/api/logs/clear', { confirm: 'clear' }))) {
            cleared = false;
            clearing = false;
            render();
        }
    }

    function init() {
        App.$('logs-pause').addEventListener('click', () => {
            paused = !paused;
            App.$('logs-pause').textContent = paused ? 'Resume' : 'Pause';
        });
        App.$('logs-record').addEventListener('click', onRecord);
        App.$('logs-clear').addEventListener('click', onClear);

        poll();
    }

    function onStatus(status) {
        flags = status.logs ? status.logs.flags : 0;
        render();
    }

    return { html, init, onStatus };
})());
