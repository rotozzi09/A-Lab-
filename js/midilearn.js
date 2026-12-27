// Sistema profissional de MIDI Learn (CC, Note, Program Change, Pitch Bend, Aftertouch).
// Persistência automática em localStorage ("labpiano.midimap") com migração do formato legado.
// Suporta aprendizado direto no painel ou pela aba MIDI Learn em Audio/MIDI Settings.

const KEY = "labpiano.midimap";
const learnableCC = (cc) => cc >= 0 && cc < 120 && cc !== 64;

function heading(el) {
  const h = el.closest(".fx-block")?.querySelector(".blk-h") ?? el.closest(".module")?.querySelector("h2");
  if (!h) return "";
  const txt = [...h.childNodes].filter((n) => n.nodeType === 3).map((n) => n.textContent.trim()).filter(Boolean).join(" ");
  return txt || h.textContent.trim();
}

export function formatMidiBadge(a) {
  if (!a) return "";
  const chSuffix = a.channel && a.channel !== "all" ? `·C${a.channel}` : "";
  switch (a.msgType) {
    case "note": return `N${a.number}${chSuffix}`;
    case "pc": return `PC${a.number}${chSuffix}`;
    case "pb": return `PB${chSuffix}`;
    case "at": return `AT${a.number ? a.number : ""}${chSuffix}`;
    default: return `CC${a.number}${chSuffix}`;
  }
}

export function formatMidiSource(a) {
  if (!a) return "—";
  const ch = a.channel && a.channel !== "all" ? `Ch ${a.channel}` : "Todos (Omni)";
  switch (a.msgType) {
    case "note": return `Note #${a.number} · ${ch}`;
    case "pc": return `Program Change #${a.number} · ${ch}`;
    case "pb": return `Pitch Bend · ${ch}`;
    case "at": return `Aftertouch${a.number ? ` #${a.number}` : ""} · ${ch}`;
    default: return `CC ${a.number} · ${ch}`;
  }
}

function makeId() {
  return `m_${Date.now().toString(36)}_${Math.random().toString(36).slice(2, 7)}`;
}

function channelMatches(aCh, incomingCh) {
  if (!aCh || aCh === "all") return true;
  return Number(aCh) === Number(incomingCh);
}

function channelsConflict(chA, chB) {
  if (!chA || chA === "all" || !chB || chB === "all") return true;
  return Number(chA) === Number(chB);
}

export function mountMidiLearn({ root, button, knobs, drawbars, notify, onLearnStateChange }) {
  const targets = new Map(); // id → { id, el, name, category, apply(v, prev), toggle }
  const subscribers = new Set();

  let assignments = [];
  let mode = false;
  let armed = null;
  let lastEvent = null;
  const lastValues = new Map(); // assignment key -> prev numeric 0..127

  const emitChange = () => {
    const snap = getSnapshot();
    onLearnStateChange?.({ mode, armed, armedName: armed ? targets.get(armed)?.name || armed : null });
    for (const fn of subscribers) {
      try { fn(snap); } catch (err) { console.warn("midiLearn subscriber error:", err); }
    }
  };

  const add = (el, id, label, apply, toggle = false, category = null) => {
    if (!el) return;
    el.dataset.learn = id;
    const sec = category || heading(el) || "Painel";
    const fullName = sec && sec !== label && !label.startsWith(sec) ? `${sec} · ${label}` : label;
    targets.set(id, { id, el, name: fullName, category: sec, apply, toggle });
  };
  const layerB = (p) => (p.startsWith("B.") || p.includes(".B.") ? " B" : "");

  for (const el of root.querySelectorAll(".knob[data-param], .fader[data-param]")) {
    const p = el.dataset.param;
    add(el, `k:${p}`, (el.getAttribute("aria-label") || el.dataset.label || p) + layerB(p), (v) => knobs.get(p)?.set(v / 127), false);
  }
  for (const el of root.querySelectorAll(".selector[id]:not(.multi)")) {
    const opts = [...el.querySelectorAll("button:not(.cycle)")];
    add(el, `s:${el.id}`, el.getAttribute("aria-label") || el.id, (v) => {
      if (!opts.length) return;
      const b = opts[Math.min(opts.length - 1, Math.floor((v * opts.length) / 128))];
      if (b && !b.classList.contains("on")) b.click();
    }, false);
  }
  for (const el of root.querySelectorAll(".selector.multi[id] button")) {
    add(el, `t:${el.parentElement.id}:${[...el.parentElement.children].indexOf(el)}`, el.textContent.trim(), () => el.click(), true);
  }
  for (const el of root.querySelectorAll("button[data-on]")) {
    add(el, `on:${el.dataset.on}`, "On/Off", () => el.click(), true);
  }
  for (const el of root.querySelectorAll(".lbtn[data-lsec][data-layer]")) {
    const s = el.dataset.lsec;
    const L = el.dataset.layer;
    const capS = s[0].toUpperCase() + s.slice(1);
    add(el, `layer:${s}:${L}`, `Layer ${L}`, () => el.click(), true, capS);
  }
  const storeBtn = root.querySelector("#storeBtn");
  if (storeBtn) add(storeBtn, "prog:store", "Store", () => storeBtn.click(), true, "Program");
  const sustainBtn = root.querySelector("#sustainBtn");
  if (sustainBtn) add(sustainBtn, "prog:sustain", "Sustain", () => sustainBtn.click(), true, "Program");
  const panicBtn = root.querySelector("#panicBtn");
  if (panicBtn) add(panicBtn, "prog:panic", "Panic", () => panicBtn.click(), true, "Program");
  for (const el of root.querySelectorAll("#programs .btn")) {
    const num = el.textContent.trim();
    add(el, `prog:${num}`, `Program ${num}`, () => el.click(), true, "Program");
  }
  for (const [cid, api] of Object.entries(drawbars)) {
    root.querySelectorAll(`#${cid} .drawbar`).forEach((el, i) => {
      add(
        el,
        `d:${cid}:${i}`,
        (el.getAttribute("aria-label") || `Drawbar ${i + 1}`) + (cid.endsWith("B") ? " B" : ""),
        (v) => {
          const lvl = Math.round((v * 8) / 127);
          if (api.setBar) {
            api.setBar(i, lvl);
          } else {
            const lv = api.get();
            lv[i] = lvl;
            api.set(lv);
          }
        },
        false,
        cid.endsWith("B") ? "Organ B" : "Organ"
      );
    });
  }

  function normalizeAssignment(raw) {
    if (!raw || typeof raw !== "object" || !raw.targetId) return null;
    const msgType = ["cc", "note", "pc", "pb", "at"].includes(raw.msgType) ? raw.msgType : "cc";
    const number = Math.max(0, Math.min(127, Number(raw.number) || 0));
    const chRaw = raw.channel;
    const channel = chRaw === "all" || chRaw == null ? "all" : Math.max(1, Math.min(16, Number(chRaw) || 1));
    const target = targets.get(raw.targetId);
    const defaultMode = target?.toggle ? "toggle" : "abs";
    const m = ["abs", "toggle", "inv"].includes(raw.mode) ? raw.mode : defaultMode;
    return {
      id: String(raw.id || makeId()),
      targetId: String(raw.targetId),
      msgType,
      number,
      channel,
      mode: m,
      lastValue: raw.lastValue != null ? Math.max(0, Math.min(127, Number(raw.lastValue) || 0)) : null,
      updatedAt: Number(raw.updatedAt) || Date.now(),
    };
  }

  function loadSaved() {
    try {
      const parsed = JSON.parse(localStorage.getItem(KEY) || "{}");
      if (parsed && parsed.version === 2 && Array.isArray(parsed.assignments)) {
        assignments = parsed.assignments.map(normalizeAssignment).filter(Boolean);
        return;
      }
      // Migração do formato legado: { "74": "k:cutoff", ... }
      if (parsed && typeof parsed === "object" && !Array.isArray(parsed)) {
        const migrated = [];
        for (const [ccKey, targetId] of Object.entries(parsed)) {
          const cc = Number(ccKey);
          if (!Number.isFinite(cc) || typeof targetId !== "string") continue;
          const t = targets.get(targetId);
          migrated.push({
            id: makeId(),
            targetId,
            msgType: "cc",
            number: Math.max(0, Math.min(127, cc)),
            channel: "all",
            mode: t?.toggle ? "toggle" : "abs",
            lastValue: null,
            updatedAt: Date.now(),
          });
        }
        assignments = migrated;
        if (migrated.length) save();
      }
    } catch {
      assignments = [];
    }
  }

  function save() {
    try {
      localStorage.setItem(KEY, JSON.stringify({ version: 2, assignments }));
    } catch {
      // sem storage disponível
    }
  }

  const assignmentForTarget = (targetId) => assignments.find((a) => a.targetId === targetId) || null;

  function badges() {
    for (const [id, t] of targets) {
      const a = assignmentForTarget(id);
      if (a) {
        t.el.dataset.cc = formatMidiBadge(a);
        t.el.classList.add("midi-mapped");
      } else {
        delete t.el.dataset.cc;
        t.el.classList.remove("midi-mapped");
      }
    }
  }

  loadSaved();
  badges();

  function setArmed(id) {
    root.querySelector("[data-learn].learn-armed")?.classList.remove("learn-armed");
    armed = id && targets.has(id) ? id : null;
    if (armed) {
      targets.get(armed).el.classList.add("learn-armed");
      notify?.(null, `MIDI Learn: ${targets.get(armed).name}`, "Movimente um knob, fader, pad ou tecla no controlador");
    }
    button?.classList.toggle("armed", Boolean(armed));
    emitChange();
  }

  function setMode(on, { silent = false } = {}) {
    mode = Boolean(on);
    document.body.classList.toggle("midi-learn", mode);
    if (button) {
      button.classList.toggle("on", mode);
      button.setAttribute("aria-pressed", mode);
    }
    if (!mode) {
      setArmed(null);
    } else {
      if (!silent) {
        notify?.(null, "MIDI Learn ativo: clique em um controle", `${assignments.length} mapeado(s) · Esc para concluir`);
      }
      emitChange();
    }
  }

  function upsertAssignment({ id = null, targetId, msgType = "cc", number = 0, channel = "all", mode: ctrlMode, lastValue = null }) {
    if (!targets.has(targetId)) return { assignment: null, replacedTargetName: null };
    const norm = normalizeAssignment({ id, targetId, msgType, number, channel, mode: ctrlMode, lastValue });
    let replacedTargetName = null;

    assignments = assignments.filter((existing) => {
      if (existing.targetId === norm.targetId) return false;
      const sameMsg =
        existing.msgType === norm.msgType &&
        (norm.msgType === "pb" || existing.number === norm.number) &&
        channelsConflict(existing.channel, norm.channel);
      if (sameMsg) {
        replacedTargetName = targets.get(existing.targetId)?.name || existing.targetId;
        return false;
      }
      return true;
    });

    assignments.push(norm);
    save();
    badges();
    emitChange();
    return { assignment: norm, replacedTargetName };
  }

  function updateAssignment(id, patch) {
    const idx = assignments.findIndex((a) => a.id === id);
    if (idx < 0) return null;
    const merged = { ...assignments[idx], ...patch, id, updatedAt: Date.now() };
    const res = upsertAssignment(merged);
    return res.assignment;
  }

  function removeAssignment(idOrTargetId) {
    const prevLen = assignments.length;
    assignments = assignments.filter((a) => a.id !== idOrTargetId && a.targetId !== idOrTargetId);
    if (assignments.length !== prevLen) {
      save();
      badges();
      emitChange();
      return true;
    }
    return false;
  }

  function clearAll() {
    assignments = [];
    lastValues.clear();
    save();
    badges();
    emitChange();
  }

  if (button) {
    button.addEventListener("click", () => setMode(!mode));
    addEventListener("keydown", (e) => {
      if (e.key === "Escape" && mode) setMode(false);
    });
  }

  // No modo MIDI Learn, clicar num controle do painel o arma em vez de alterar o valor.
  const targetAt = (e) => e.target?.closest?.("[data-learn]");
  const intercept = (e) => {
    if (!mode) return;
    const el = targetAt(e);
    if (!el) return;
    e.preventDefault();
    e.stopPropagation();
    if (e.type === "pointerdown" && e.button === 0) setArmed(el.dataset.learn);
  };
  for (const t of ["pointerdown", "click", "dblclick"]) root.addEventListener(t, intercept, true);

  // Menu de contexto rápido no controle (clique direito)
  const menu = document.createElement("div");
  menu.className = "learn-menu";
  menu.setAttribute("role", "menu");
  menu.hidden = true;
  document.body?.appendChild(menu);
  const closeMenu = () => { menu.hidden = true; };

  root.addEventListener("contextmenu", (e) => {
    const el = targetAt(e);
    if (!el) return;
    e.preventDefault();
    const id = el.dataset.learn;
    const target = targets.get(id);
    if (!target) return;
    const existing = assignmentForTarget(id);
    const n = assignments.length;
    const items = [["learn", "Aprender MIDI"]];
    if (existing) items.push(["clear", `Remover ${formatMidiBadge(existing)}`]);
    if (armed) items.push(["cancel", "Cancelar aprendizado"]);
    if (n) items.push(["clearAll", `Remover todos (${n})`]);
    menu.innerHTML =
      `<div class="lm-title">${target.name}</div>` +
      items.map(([k, t]) => `<button type="button" role="menuitem" data-k="${k}">${t}</button>`).join("");
    menu.hidden = false;
    menu.style.left = `${Math.min(e.clientX, (window.innerWidth || 1200) - menu.offsetWidth - 8)}px`;
    menu.style.top = `${Math.min(e.clientY, (window.innerHeight || 800) - menu.offsetHeight - 8)}px`;
    menu.onclick = (ev) => {
      const k = ev.target.closest("button")?.dataset.k;
      if (k === "learn") setArmed(id);
      else if (k === "clear") {
        removeAssignment(id);
        notify?.(null, `${target.name}: associação removida`, null);
      } else if (k === "cancel") setArmed(null);
      else if (k === "clearAll") {
        clearAll();
        notify?.(null, "MIDI Learn: todas as associações removidas", null);
      }
      closeMenu();
    };
    menu.querySelector("button")?.focus();
  });
  addEventListener("pointerdown", (e) => { if (!menu.hidden && !menu.contains(e.target)) closeMenu(); }, true);
  addEventListener("keydown", (e) => { if (e.key === "Escape") closeMenu(); });

  function normalizeIncomingEvent(raw) {
    if (!raw || typeof raw !== "object") return null;
    const st = Number(raw.status) || 0;
    const cmd = st & 0xf0;
    const ch = Number(raw.channel) || ((st & 0x0f) + 1);
    const d1 = Math.max(0, Math.min(127, Number(raw.data1) || 0));
    const d2 = Math.max(0, Math.min(127, Number(raw.data2) || 0));

    if (cmd === 0xb0) {
      if (!learnableCC(d1)) return null;
      return { msgType: "cc", number: d1, channel: ch, value: d2, isNoteOff: false, label: `CC ${d1}` };
    }
    if (cmd === 0x90) {
      const isOff = d2 === 0;
      return { msgType: "note", number: d1, channel: ch, value: d2, isNoteOff: isOff, label: `Nota #${d1}` };
    }
    if (cmd === 0x80) {
      return { msgType: "note", number: d1, channel: ch, value: 0, isNoteOff: true, label: `Nota #${d1}` };
    }
    if (cmd === 0xc0) {
      return { msgType: "pc", number: d1, channel: ch, value: 127, isNoteOff: false, label: `PC #${d1}` };
    }
    if (cmd === 0xe0) {
      const v14 = ((d2 << 7) | d1) >> 7;
      return { msgType: "pb", number: 0, channel: ch, value: Math.max(0, Math.min(127, v14)), isNoteOff: false, label: "Pitch Bend" };
    }
    if (cmd === 0xa0) {
      return { msgType: "at", number: d1, channel: ch, value: d2, isNoteOff: false, label: `Poly AT #${d1}` };
    }
    if (cmd === 0xd0) {
      return { msgType: "at", number: 0, channel: ch, value: d1, isNoteOff: false, label: "Aftertouch" };
    }
    return null;
  }

  function handleEvent(rawEvent) {
    const ev = normalizeIncomingEvent(rawEvent);
    if (!ev) return false;

    lastEvent = {
      msgType: ev.msgType,
      number: ev.number,
      channel: ev.channel,
      value: ev.value,
      label: ev.label,
      timestamp: Date.now(),
    };

    // Modo aprendizado armado: ignora Note Off para não capturar ao soltar tecla
    if (armed) {
      if (ev.isNoteOff) {
        emitChange();
        return false;
      }
      const targetId = armed;
      const target = targets.get(targetId);
      const { assignment, replacedTargetName } = upsertAssignment({
        targetId,
        msgType: ev.msgType,
        number: ev.number,
        channel: "all",
        lastValue: ev.value,
      });
      setArmed(null);
      if (assignment && target) {
        const msg = replacedTargetName
          ? `Reatribuído de "${replacedTargetName}" para ${target.name}`
          : (mode ? "Clique em outro controle ou Concluir" : null);
        notify?.(null, `${formatMidiSource(assignment)} → ${target.name}`, msg);
      }
      return true;
    }

    // Execução de associações existentes
    let matched = false;
    let updatedLastVal = false;
    for (const a of assignments) {
      if (a.msgType !== ev.msgType) continue;
      if (a.msgType !== "pb" && a.number !== ev.number) continue;
      if (!channelMatches(a.channel, ev.channel)) continue;

      const t = targets.get(a.targetId);
      if (!t) continue;

      const histKey = a.id;
      const prev = lastValues.has(histKey) ? lastValues.get(histKey) : 0;
      lastValues.set(histKey, ev.value);
      a.lastValue = ev.value;
      updatedLastVal = true;

      if (ev.isNoteOff && (a.mode === "toggle" || t.toggle)) {
        matched = true;
        continue;
      }

      if (a.mode === "toggle" || t.toggle) {
        if (a.msgType === "note" || a.msgType === "pc") {
          if (!ev.isNoteOff && ev.value > 0) t.apply(ev.value);
        } else if (ev.value >= 64 && prev < 64) {
          t.apply(ev.value);
        }
      } else {
        const applied = a.mode === "inv" ? 127 - ev.value : ev.value;
        t.apply(applied);
      }
      matched = true;
    }

    if (updatedLastVal || mode) {
      emitChange();
    }
    return matched;
  }

  function getSnapshot() {
    return {
      mode,
      armed,
      armedName: armed ? targets.get(armed)?.name || armed : null,
      lastEvent: lastEvent ? { ...lastEvent } : null,
      assignments: assignments.map((a) => ({
        ...a,
        targetName: targets.get(a.targetId)?.name || a.targetId,
        isToggle: Boolean(targets.get(a.targetId)?.toggle),
      })),
    };
  }

  return {
    registerTarget(el, id, label, apply, toggle = false, category = null) {
      add(el, id, label, apply, toggle, category);
      badges();
      emitChange();
    },
    refreshBadges: badges,
    handle(cc, v) {
      return handleEvent({ status: 0xb0, data1: cc, data2: v, channel: 1, type: "cc" });
    },
    handleEvent,
    setMode,
    finish() {
      setArmed(null);
      setMode(false);
    },
    armTarget(id) {
      if (!id) { setArmed(null); return; }
      if (!mode) setMode(true, { silent: true });
      setArmed(id);
    },
    getMode: () => mode,
    getArmed: () => armed,
    getLastEvent: () => (lastEvent ? { ...lastEvent } : null),
    listTargets() {
      return [...targets.values()].map((t) => ({
        id: t.id,
        name: t.name,
        category: t.category,
        toggle: t.toggle,
      }));
    },
    getAssignments() {
      return getSnapshot().assignments;
    },
    assignManual(spec) {
      return upsertAssignment(spec);
    },
    updateAssignment,
    removeAssignment,
    clearAll,
    subscribe(fn) {
      subscribers.add(fn);
      try { fn(getSnapshot()); } catch {}
      return () => subscribers.delete(fn);
    },
  };
}