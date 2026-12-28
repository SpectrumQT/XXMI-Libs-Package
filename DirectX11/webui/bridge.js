(() => {
    "use strict";
    const web = window.chrome.webview;
    const controls = new Map();
    const pending = new Map();
    const all = selector => Array.from(document.querySelectorAll(selector));
    let token, status, syncTimer, seq = 0;

    function send(op, fields = {}) {
        web.postMessage({ v: 1, doc: token, op, ...fields });
    }

    function request(op, control, fields) {
        if (control.pending || syncTimer) {
            if (control.state) render(control);
            return;
        }
        control.pending = ++seq;
        control.inputs.forEach(input => input.disabled = true);
        pending.set(seq, control);
        control.timeout = setTimeout(() => {
            if (syncTimer) return;
            status.textContent = "Waiting for the game.";
            send("sync");
            syncTimer = setTimeout(() => send("close"), 5000);
        }, 5000);
        send(op, { seq, ...fields });
    }

    function complete(control) {
        clearTimeout(control.timeout);
        control.pending = 0;
        control.inputs.forEach(input => input.disabled = false);
    }

    function render(control) {
        const state = control.state;
        for (const input of control.inputs) {
            input.disabled = !state.writable || !!control.pending;
            if (control.drag) continue;
            if (control.step) input.value = state.value;
            else input.checked = state.valid && state.value === (input.type === "checkbox" ? 1 : Number(input.value));
        }
        if (!control.drag) {
            const label = state.valid ? String(Number(state.value.toPrecision(7))) : "—";
            control.outputs.forEach(output => output.textContent = label);
        }
    }

    function apply(values) {
        for (const state of values) {
            const c = controls.get(state.id);
            if (c.state && state.rev < c.state.rev) continue;
            if (c.drag && c.drag !== state.rev) {
                c.cancelled = true;
                c.drag = 0;
                status.textContent = "Value changed during editing.";
            }
            c.state = state;
            render(c);
        }
    }

    function bind(c, input) {
        if (input.tagName !== "INPUT") throw Error("Expected input");
        if (c.step && input.type === "range") {
            input.min = c.min;
            input.max = c.min + c.step * c.ticks;
            input.step = c.step;
            input.addEventListener("pointerdown", () => {
                c.drag = c.state.rev;
                c.cancelled = false;
            });
            input.addEventListener("input", () => {
                c.outputs.forEach(output => output.textContent = input.value);
            });
            input.addEventListener("pointercancel", () => {
                c.cancelled = true;
                c.drag = 0;
                render(c);
            });
            input.addEventListener("pointerup", () => {
                setTimeout(() => { c.drag = 0; if (!c.pending) render(c); }, 0);
            });
        } else if (input.type === "checkbox") {
            if (c.choices.length !== 2 || !c.choices.includes(0) || !c.choices.includes(1)) throw Error("Expected boolean");
        } else if (input.type !== "radio" || !input.name || !c.choices.includes(Number(input.value))) {
            throw Error("Invalid choice");
        }
        c.inputs.push(input);
        input.addEventListener("change", event => {
            const rev = c.drag || c.state.rev;
            c.drag = 0;
            if (c.cancelled || !event.isTrusted || !c.state.writable) return render(c);
            const selection = c.step
                ? { tick: Math.round((Number(input.value) - c.min) / c.step) }
                : { choice: input.type === "checkbox" ? Number(input.checked) : Number(input.value) };
            request("commit", c, { id: c.id, rev, ...selection });
        });
    }

    function init(message) {
        token = message.doc;
        if (document.querySelector("input:not([data-xxmi-bind]), select, textarea, [contenteditable], [autofocus], form"))
            throw Error("Unsupported interactive element");
        document.addEventListener("dragstart", event => event.preventDefault(), true);
        const aliases = new Map();
        for (const c of message.controls) {
            c.inputs = [];
            c.outputs = [];
            aliases.set(c.alias, c);
            controls.set(c.id, c);
        }
        const closers = all("[data-xxmi-close]");
        const areas = all("[data-xxmi-status]");
        if (closers.length !== 1 || areas.length !== 1 || closers[0].type !== "button") throw Error("Missing close or status");
        status = areas[0];
        closers[0].addEventListener("click", event => { if (event.isTrusted) send("close"); });
        for (const node of all("[data-xxmi-text]")) {
            if (!["SPAN", "OUTPUT"].includes(node.tagName)) throw Error("Expected text output");
            aliases.get(node.dataset.xxmiText).outputs.push(node);
        }
        for (const node of all("[data-xxmi-bind]")) bind(aliases.get(node.dataset.xxmiBind), node);
        const groups = new Set();
        for (const c of controls.values()) {
            if (c.inputs.some(i => i.type === "radio")) {
                const group = c.inputs[0].name;
                if (groups.has(group) || c.inputs.length !== c.choices.length ||
                    c.inputs.some(i => i.name !== group || i.type !== "radio") ||
                    new Set(c.inputs.map(i => Number(i.value))).size !== c.choices.length) throw Error("Invalid group");
                groups.add(group);
            }
        }
        const actions = message.actions.map(() => ({ inputs: [] }));
        for (const button of all("[data-xxmi-action]")) {
            const id = message.actions.indexOf(button.dataset.xxmiAction);
            if (id < 0 || button.type !== "button" || button.hasAttribute("data-xxmi-close")) throw Error("Invalid action");
            const action = actions[id];
            action.inputs.push(button);
            button.addEventListener("click", event => { if (event.isTrusted) request("invoke", action, { id }); });
        }
        apply(message.values);
        send("ready");
    }

    web.addEventListener("message", event => {
        const m = event.data;
        if (m.v !== 1) return;
        if (!token && m.op === "init") {
            try { init(m); } catch { send("invalid"); }
            return;
        }
        if (m.doc !== token) return;
        if (m.op === "result") {
            if (m.status === "resync") {
                clearTimeout(syncTimer);
                syncTimer = undefined;
                pending.forEach(complete);
                pending.clear();
                seq = m.seq;
                status.textContent = "Settings refreshed.";
                return apply(m.values);
            }
            const c = pending.get(m.seq);
            if (c) {
                pending.delete(m.seq);
                complete(c);
                status.textContent = ({ conflict: "Value changed.", locked: "Setting is locked.",
                    invalid: "Invalid value." })[m.status] || "";
            }
        }
        apply(m.values);
    });
})();
