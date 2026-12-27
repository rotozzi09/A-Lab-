// WorkestraPiano — Painel nativo macOS (CoreAudio + CoreMIDI + AVFoundation + libc++).
import { fx, organApi, synthApi, synthApiB, layers, DRAWBARS } from "./audio.js";
import { nativeBridge, arrayBufferToBase64 } from "./native-bridge.js";
import * as piano from "./piano.js";
import * as strings from "./strings.js";
import * as sampler from "./sampler.js";
import { readSf2, noteName } from "./sf2reader.js";
import { mountContinuous, mountSelector, mountDrawbars, mountKeyboard, mountSeg, mountWheels } from "./controls.js";
import { icon, mountIcons } from "./icons.js";
import { fetchAccess, lockBlock, lockedNotice } from "./access.js";
import { mountTabs, mountKeyNav } from "./mobile.js";
import { mountMidiLearn } from "./midilearn.js";
import { mountWorkstation, CONT_KEYS } from "./workstation.js";
import { mountAudioMidi, DEFAULT_ROUTING } from "./audiomidi.js";
import { getHashCacheKey, checkNativeCachedPath } from "./soundcache.js";

function base64ToUint8Array(b64) {
  const bin = atob(b64);
  const out = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i);
  return out;
}

function attachNativeSlice(entry) {
  if (!entry || !entry.nativePath || !nativeBridge.active) return entry;
  entry.slice = (a, b) => ({
    arrayBuffer: async () => {
      const res = await nativeBridge.request("readFileSlice", { path: entry.nativePath, start: a, end: b });
      return base64ToUint8Array(res.base64).buffer;
    }
  });
  return entry;
}

const hasPlayableSource = (s) => Boolean(
  s && (s.converted || s.file || s.url || (nativeBridge.active && (s.nativePath || s.nativeConvertedPath)))
);

async function readSourceBytes(s) {
  if (s.file) return await s.file.arrayBuffer();
  if (s.nativePath && nativeBridge.active) {
    const res = await nativeBridge.request("readFileSlice", { path: s.nativePath, start: 0, end: -1 });
    return base64ToUint8Array(res.base64).buffer;
  }
  if (!s?.url) {
    throw new Error(`Arquivo local não vinculado para "${s?.name || "timbre"}"`);
  }
  const r = await fetch(s.url);
  if (!r.ok) throw new Error(`HTTP ${r.status} ao baixar ${s.name}`);
  const ct = (r.headers.get("content-type") || "").toLowerCase();
  if (ct.includes("text/html")) {
    throw new Error(`Arquivo não encontrado no servidor: ${s.name}`);
  }
  return await r.arrayBuffer();
}

const $ = (id) => document.getElementById(id);
let access = { full: true };
async function setup() {
  try {
    access = await fetchAccess();
    mountIcons();
    
    // Render lists and load initial sound
    renderPianoList();
    renderStringsList();
    renderSynthList();
    showSynthPreset();

    loadUrlParamSound().then((embedded) => {
      if (!embedded) loadServerSounds().then(() => {
        const lastIdx = (() => {
          try {
            const saved = localStorage.getItem("labpiano.last_program");
            if (saved !== null && programs[Number(saved)]) return Number(saved);
          } catch {}
          return programs[0] ? 0 : -1;
        })();

        if (lastIdx >= 0 && programs[lastIdx]) {
          state.program = lastIdx;
          recall(programs[lastIdx]);
          showProgram();
          oled(`Program ${lastIdx + 1}`, "Preset restaurado", layerSummary());
        } else if (pianoSounds.A.length && loadedIndex.A < 0 && hasPlayableSource(pianoSounds.A[0])) {
          selectPiano(0, "A");
        }
        if (!anyLoading()) loadNoticeDone();
      });
    });
    loadUrlParamSynth();
    if (!programs[0]) {
      if (!nativeBridge.active) {
        oled("Modo Visual (Navegador)", "Áudio Web removido · Use app Mac", "Compile via Xcode para tocar");
      } else {
        oled("WorkestraPiano", "Carregue um SoundFont ou ligue Organ/Synth", layerSummary());
      }
    }
  } catch (e) {
    console.error("Setup error:", e);
    loadNoticeDone();
  }
}

const SECTIONS = ["organ", "piano", "synth", "strings"];
const LAYERS = ["A", "B"];
const state = {
  on: { organ: false, piano: true, synth: false, strings: false },
  oct: { organ: 0, piano: 0, synth: 0, strings: 0 },
  focus: { organ: "A", piano: "A", synth: "A", strings: "A" }, // layer em edição em cada seção
  transpose: 0,
  curve: 1,
  sustain: false,
  program: 0,
  splitArmed: false,
  pianoName: null,
  pianoNameB: null,
  stringsName: null,
  stringsNameB: null,
  synthName: null,
};
const pianoSounds = { A: [], B: [] };
const synthSounds = [];
const stringsSounds = [];
const loadedIndex = { A: -1, B: -1 }; // piano carregado em cada layer
let synthLoading = null;
let isRecalling = false;
const pianoReqSeq = { A: 0, B: 0 };
const stringsReqSeq = { A: 0, B: 0 };
let synthReqSeq = 0;
const synthOf = (L) => (L === "B" ? synthApiB : synthApi);
const pianoOf = (L) => (L === "B" ? piano.B : piano);
const stringsOf = (L) => (L === "B" ? strings.B : strings);
const anyLoading = () => Boolean(pianoLoading.A || pianoLoading.B || stringsLoadingState.A || stringsLoadingState.B || synthLoading);
const cloneData = (v) => (v == null ? v : JSON.parse(JSON.stringify(v)));

// Displays de 7 segmentos: programa (A:01), transpose, oitava de cada seção e de cada layer, split.
const segProg = mountSeg($("segNum"), 3, { colon: 1 });
const segTrans = mountSeg($("segTrans"), 3);
const segSplit = mountSeg($("segSplit"), 3);
const segOct = Object.fromEntries([...document.querySelectorAll("[data-octv]")].map((el) => [el.dataset.octv, mountSeg(el, 2)]));
const segLOct = Object.fromEntries([...document.querySelectorAll("[data-loctv]")].map((el) => [el.dataset.loctv, mountSeg(el, 2)]));
const signed = (v) => (v > 0 ? `+${v}` : String(v));
const segSigned = (v) => (v < 0 ? String(v) : ` ${v}`);


// ---------- Display ----------
let loadNoticeTimeout = null;

function loadNotice(title, detail, progress) {
  const box = $("loadBanner");
  if (!box) return;
  box.hidden = false;
  document.body.classList.add("is-loading-sound");
  if (title != null) $("loadBannerTitle").textContent = title;
  if (detail != null) $("loadBannerDetail").textContent = detail;
  const p = Math.max(0, Math.min(1, Number(progress) || 0));
  $("loadBannerBar").style.width = `${Math.round(p * 100)}%`;
  $("loadBannerPct").textContent = `${Math.round(p * 100)}%`;

  if (!loadNoticeTimeout) {
    loadNoticeTimeout = setTimeout(() => {
      if ($("loadBannerClose")) $("loadBannerClose").hidden = false;
    }, 4000);
  }
}

function hideLoadNotice() {
  const box = $("loadBanner");
  if (box) box.hidden = true;
  document.body.classList.remove("is-loading-sound");
  if ($("loadBannerClose")) $("loadBannerClose").hidden = true;
  if (loadNoticeTimeout) {
    clearTimeout(loadNoticeTimeout);
    loadNoticeTimeout = null;
  }
}

function loadNoticeDone() {
  if (anyLoading()) return;
  setTimeout(() => {
    if (!anyLoading()) hideLoadNotice();
  }, 250);
}

function loadNoticeFail(message) {
  loadNotice("Não carregou", message || "Tente de novo", 0);
  if (loadNoticeTimeout) {
    clearTimeout(loadNoticeTimeout);
    loadNoticeTimeout = null;
  }
  if ($("loadBannerClose")) $("loadBannerClose").hidden = false;
}

$("loadBannerClose")?.addEventListener("click", hideLoadNotice);

let lastOledL1 = null;
let lastOledL2 = null;
let lastOledBarPct = -1;
function oled(title, l1, l2, progress) {
  const t = $("oledTitle");
  if (title != null && t.textContent !== title) {
    t.textContent = title;
    t.classList.remove("swap");
    void t.offsetWidth; // reinicia a animação de troca de título
    t.classList.add("swap");
  }
  if (l1 != null && l1 !== lastOledL1) {
    lastOledL1 = l1;
    $("oledLine1").textContent = l1;
  }
  if (l2 != null && l2 !== lastOledL2) {
    lastOledL2 = l2;
    $("oledLine2").textContent = l2;
  }
  const pct = Math.round((progress ?? 0) * 100);
  if (pct !== lastOledBarPct) {
    lastOledBarPct = pct;
    $("oledBar").style.width = `${pct}%`;
  }
}
// Linha de status do OLED: seções e layers ligadas, pedal e split (como no nativo).
function oledStatus() {
  const parts = SECTIONS.map((s) => {
    const ls = LAYERS.map((L) => `<b class="${state.on[s] && layers.get(s, L).on ? "on" : ""}">${L}</b>`).join("");
    return `<span class="st ${state.on[s] ? "on" : ""}">${icon({ organ: "drawbars", piano: "piano", synth: "synth", strings: "strings" }[s], { size: 11, stroke: 1.2 })}${ls}</span>`;
  });
  if (anySplit()) parts.push(`<span class="st on">${icon("split", { size: 11, stroke: 1.2 })}${noteName(layers.split())}</span>`);
  parts.push(`<span class="st ${state.sustain ? "on" : ""}">${icon("pedal", { size: 11, stroke: 1.2 })}</span>`);
  $("oledStatus").innerHTML = parts.join("");
}
function showProgram() {
  const num = String(state.program + 1).padStart(2, "0");
  segProg.set(`A:${num}`, `Programa A:${num}`);
  document.querySelectorAll("#programs .btn").forEach((b, i) => { b.classList.toggle("on", i === state.program); b.setAttribute("aria-pressed", i === state.program); });
  audioMidi?.setProgramIndex?.(state.program);
}
function layerSummary() {
  return SECTIONS.filter((s) => state.on[s]).map((s) => {
    const ls = LAYERS.filter((L) => layers.get(s, L).on).join("+");
    return `${s[0].toUpperCase() + s.slice(1)} ${ls}`;
  }).join(" · ") || "Nenhuma seção ligada";
}

// ---------- Controles contínuos ----------
const FX = { master: "master", bass: "bass", mid: "mid", treble: "treble", comp: "comp", chorus: "chorus",
  delay: "delay", delayTime: "delayTime", delayFeedback: "delayFeedback", reverb: "reverb", reverbSize: "reverbSize",
  reverbTone: "reverbTone", modRate: "mod1Rate", modAmount: "mod1Amount", stringsCutoff: "stringsCutoff" };
const SYNTH = new Set(["detune", "cutoff", "reso", "fenv", "attack", "decay", "sustain", "release"]);
const knobs = mountContinuous(document, (param, v) => {
  const parts = param.split(".");
  const head = parts[0];

  if (head === "L" && parts[3] === "cutoff") {
    fx.stringsCutoff(parts[2], v);
    return;
  }
  if (head === "L") return layers.set(parts[1], parts[2], { level: v });          // L.<seção>.<A|B>.level

  if (head === "amp") {
    const key = parts.length === 4 ? `${parts[1]}:${parts[2]}` : parts[1];
    fx.ampDrive(key, v);
    refreshFxLeds();
    return;
  }

  if (head === "fx" && parts[1]) {
    const key = parts.length === 4 ? `${parts[1]}:${parts[2]}` : parts[1];
    fx.modSend(key, v);
    refreshFxLeds();
    return;
  }

  if (head === "B" && SYNTH.has(parts[1])) return synthApiB.set(parts[1], v);    // B.<param> = synth da layer B
  if (FX[param]) fx[FX[param]](v);
  else if (SYNTH.has(param)) synthApi.set(param, v);
  else if (param === "drive") organApi.setDrive(v);
  else if (param.endsWith("Level")) fx.level(param.replace("Level", ""), v);

  // Se aumentou o Amount do Mod e nenhuma seção está enviando som para o FX,
  // ativa automaticamente o envio na seção ativa para o efeito soar e o LED acender
  if (param === "modAmount" && v > 0.001 && panelReady && !isRecalling) {
    const MOD_SEND_KNOBS = ["organ", "piano", "synth.A", "synth.B", "strings.A", "strings.B"];
    const anySend = MOD_SEND_KNOBS.some((k) => kv(`fx.${k}.send`) > 0.001);
    if (!anySend) {
      const targetSec = (state?.on?.piano ?? true)
        ? "piano"
        : (state?.on?.synth ? `synth.${state?.focus?.synth || "A"}`
          : (state?.on?.strings ? `strings.${state?.focus?.strings || "A"}`
            : (state?.on?.organ ? "organ" : "piano")));
      knobs.get(`fx.${targetSec}.send`)?.set(0.7);
    }
  }

  refreshFxLeds();
});

const drawbars = mountDrawbars($("drawbars"), DRAWBARS, [8, 8, 8, 0, 0, 0, 0, 0, 0], (i, lvl) => organApi.setBar(i, lvl, 0));
const drawbarsB = mountDrawbars($("drawbarsB"), DRAWBARS, [8, 3, 8, 0, 0, 0, 0, 0, 0], (i, lvl) => organApi.setBar(i, lvl, 1));
const selectors = {
  organModel: mountSelector($("organModel"), "model", (m) => organApi.setModel(m, 0)),
  organModelB: mountSelector($("organModelB"), "model", (m) => organApi.setModel(m, 1)),
  perc: mountSelector($("percSel"), "perc", (p) => organApi.setPerc(p)),
  vib: mountSelector($("vibSel"), "vib", (v) => organApi.setVib(+v)),
  rotary: mountSelector($("rotarySel"), "rotary", (v) => organApi.setRotary(+v)),
  curve: mountSelector($("curveSel"), "curve", (v) => { state.curve = +v; nativeBridge.send("routing", { curve: state.curve }); }),
  timbre: mountSelector($("timbreSel"), "timbre", (v) => fx.timbre(+v)),
  osc: mountSelector($("oscSel"), "osc", (v) => synthApi.set("osc", v)),
  oscB: mountSelector($("oscSelB"), "osc", (v) => synthApiB.set("osc", v)),
  modType: mountSelector($("modType"), "mod", (v) => fx.mod1Type(v)),
  delayMode: mountSelector($("delayMode"), "dmode", (v) => fx.delayMode(v)),
  reverbType: mountSelector($("reverbType"), "rtype", (v) => fx.reverbType(v)),
  amp_organ: mountSelector($("amp_organ"), "amp", (t) => { fx.ampType("organ", t); refreshFxLeds(); }),
  amp_piano: mountSelector($("amp_piano"), "amp", (t) => { fx.ampType("piano", t); refreshFxLeds(); }),
  amp_synth_A: mountSelector($("amp_synth_A"), "amp", (t) => { fx.ampType("synth:A", t); refreshFxLeds(); }),
  amp_synth_B: mountSelector($("amp_synth_B"), "amp", (t) => { fx.ampType("synth:B", t); refreshFxLeds(); }),
  amp_strings_A: mountSelector($("amp_strings_A"), "amp", (t) => { fx.ampType("strings:A", t); refreshFxLeds(); }),
  amp_strings_B: mountSelector($("amp_strings_B"), "amp", (t) => { fx.ampType("strings:B", t); refreshFxLeds(); }),
};
selectors.amp_synth = selectors.amp_synth_A;
selectors.amp_strings = selectors.amp_strings_A;

organApi.setRotary(0);
organApi.setVib(0);

const ORGAN_MODELS = ["b3", "pipe1", "pipe2", "bass", "farf", "vox"];
const cycleOrganModel = () => {
  const L = state.focus.organ || "A";
  const manual = L === "B" ? 1 : 0;
  const current = organApi.model(manual) || "b3";
  const idx = ORGAN_MODELS.indexOf(current);
  const next = ORGAN_MODELS[(idx >= 0 ? idx + 1 : 0) % ORGAN_MODELS.length];
  organApi.setModel(next, manual);
  if (L === "B") selectors.organModelB.set(next);
  else selectors.organModel.set(next);
  oled(null, `Organ Model: ${next.toUpperCase()}`, layerSummary(), 0);
};
$("organModelCycleBtn")?.addEventListener("click", cycleOrganModel);

const PERC_MODES = [
  { name: "OFF", state: { on: false, third: false, fast: false } },
  { name: "2ND SLOW", state: { on: true, third: false, fast: false } },
  { name: "2ND FAST", state: { on: true, third: false, fast: true } },
  { name: "3RD SLOW", state: { on: true, third: true, fast: false } },
  { name: "3RD FAST", state: { on: true, third: true, fast: true } },
];
const cycleOrganPerc = () => {
  const current = selectors.perc.get() || {};
  const idx = PERC_MODES.findIndex((p) =>
    Boolean(p.state.on) === Boolean(current.on) &&
    Boolean(p.state.third) === Boolean(current.third) &&
    Boolean(p.state.fast) === Boolean(current.fast)
  );
  const next = PERC_MODES[(idx >= 0 ? idx + 1 : 1) % PERC_MODES.length];
  selectors.perc.set(next.state);
  oled(null, `Organ Perc: ${next.name}`, layerSummary(), 0);
};
$("organPercCycleBtn")?.addEventListener("click", cycleOrganPerc);

const VIB_MODES = ["0", "1", "2"];
const cycleOrganVib = () => {
  const current = String(selectors.vib.get() ?? "0");
  const idx = VIB_MODES.indexOf(current);
  const next = VIB_MODES[(idx >= 0 ? idx + 1 : 0) % VIB_MODES.length];
  selectors.vib.set(next);
  const label = next === "1" ? "VIBRATO" : (next === "2" ? "CHORUS" : "OFF");
  oled(null, `Organ Vib/Chorus: ${label}`, layerSummary(), 0);
};
$("organVibCycleBtn")?.addEventListener("click", cycleOrganVib);

const PIANO_CURVES = [
  { val: "0.6", label: "SOFT" },
  { val: "1", label: "MED" },
  { val: "1.6", label: "HARD" },
];
const cyclePianoDynamics = () => {
  const current = String(selectors.curve.get() ?? "1");
  const idx = PIANO_CURVES.findIndex((c) => c.val === current);
  const next = PIANO_CURVES[(idx >= 0 ? idx + 1 : 0) % PIANO_CURVES.length];
  selectors.curve.set(next.val);
  oled(null, `Piano Dynamics: ${next.label}`, layerSummary(), 0);
};
$("pianoDynamicsCycleBtn")?.addEventListener("click", cyclePianoDynamics);

const PIANO_TIMBRES = [
  { val: "0", label: "OFF" },
  { val: "1", label: "SOFT" },
  { val: "2", label: "MID" },
  { val: "3", label: "BRIGHT" },
];
const cyclePianoTimbre = () => {
  const current = String(selectors.timbre.get() ?? "0");
  const idx = PIANO_TIMBRES.findIndex((t) => t.val === current);
  const next = PIANO_TIMBRES[(idx >= 0 ? idx + 1 : 0) % PIANO_TIMBRES.length];
  selectors.timbre.set(next.val);
  oled(null, `Piano Timbre: ${next.label}`, layerSummary(), 0);
};
$("pianoTimbreCycleBtn")?.addEventListener("click", cyclePianoTimbre);

// LED "ativo" dos blocos de efeito e do Amp de cada seção (regras do nativo).
// Os callbacks dos controles já disparam durante a montagem, antes de knobs/selectors existirem:
// `var` (içada como undefined) evita o erro de TDZ até o painel ficar pronto.
var panelReady = false; // eslint-disable-line no-var
const kv = (p) => knobs.get(p)?.get() ?? 0;
const MOD_SEND_KNOB_KEYS = ["organ", "piano", "synth.A", "synth.B", "strings.A", "strings.B"];
function refreshFxLeds() {
  if (!panelReady) return;
  const anySend = MOD_SEND_KNOB_KEYS.some((k) => kv(`fx.${k}.send`) > 0.001);
  const active = {
    mod: kv("modAmount") > 0.001 && anySend,
    delay: kv("delay") > 0.001,
    reverb: kv("reverb") > 0.001,
    eq: kv("chorus") > 0.001 || kv("comp") > 0.001 || ["bass", "mid", "treble"].some((p) => Math.abs(kv(p) - 0.5) > 0.01),
  };
  for (const [k, on] of Object.entries(active)) document.querySelector(`.fx-block[data-fx="${k}"]`)?.classList.toggle("on", on);
  document.querySelectorAll("[data-amp-head]").forEach((h) => {
    const key = h.dataset.ampHead;
    const selKey = key.includes(":") ? `amp_${key.replace(":", "_")}` : `amp_${key}`;
    const on = selectors[selKey]?.get() !== "off";
    h.classList.toggle("on", on);
  });
}
panelReady = true;

// Permite alternar o efeito clicando no título ou LED do bloco
const fxBlockToggles = {
  mod: () => {
    const anySend = MOD_SEND_KNOB_KEYS.some((k) => kv(`fx.${k}.send`) > 0.001);
    const targetSec = (state?.on?.piano ?? true)
      ? "piano"
      : (state?.on?.synth ? `synth.${state?.focus?.synth || "A"}`
        : (state?.on?.strings ? `strings.${state?.focus?.strings || "A"}`
          : (state?.on?.organ ? "organ" : "piano")));
    if (anySend && kv("modAmount") > 0.001) {
      MOD_SEND_KNOB_KEYS.forEach((k) => knobs.get(`fx.${k}.send`)?.set(0));
    } else {
      if (kv("modAmount") < 0.05) knobs.get("modAmount")?.set(0.5);
      if (!anySend) knobs.get(`fx.${targetSec}.send`)?.set(0.7);
    }
  },
  delay: () => {
    const cur = kv("delay");
    knobs.get("delay")?.set(cur > 0.001 ? 0 : 0.4);
  },
  reverb: () => {
    const cur = kv("reverb");
    knobs.get("reverb")?.set(cur > 0.001 ? 0 : 0.25);
  },
  eq: () => {
    const on = kv("chorus") > 0.001 || kv("comp") > 0.001 || ["bass", "mid", "treble"].some((p) => Math.abs(kv(p) - 0.5) > 0.01);
    if (on) {
      knobs.get("chorus")?.set(0);
      knobs.get("comp")?.set(0);
      knobs.get("bass")?.set(0.5);
      knobs.get("mid")?.set(0.5);
      knobs.get("treble")?.set(0.5);
    } else {
      knobs.get("bass")?.set(0.65);
      knobs.get("treble")?.set(0.65);
    }
  },
};
for (const [k, toggle] of Object.entries(fxBlockToggles)) {
  const head = document.querySelector(`.fx-block[data-fx="${k}"] .blk-h`);
  if (head) {
    head.style.cursor = "pointer";
    head.addEventListener("click", () => { toggle(); refreshFxLeds(); });
  }
}

// MIDI Learn (depois dos controles montados: usa os rótulos e os get/set deles).
var audioMidi = null; // eslint-disable-line no-var
const midiLearn = mountMidiLearn({
  root: $("instrument"),
  button: $("midiBtn"),
  knobs,
  drawbars: { drawbars, drawbarsB },
  notify: oled,
  onLearnStateChange: () => audioMidi?.syncMidiLearnState?.(),
});
midiLearn?.registerTarget?.($("organModelCycleBtn"), "organ:cycleModel", "Organ Model Cycle", () => cycleOrganModel(), true, "Organ");
midiLearn?.registerTarget?.($("organPercCycleBtn"), "organ:cyclePerc", "Organ Percussion Cycle", () => cycleOrganPerc(), true, "Organ");
midiLearn?.registerTarget?.($("organVibCycleBtn"), "organ:cycleVib", "Organ Vib/Chorus Cycle", () => cycleOrganVib(), true, "Organ");
midiLearn?.registerTarget?.($("pianoDynamicsCycleBtn"), "piano:cycleDynamics", "Piano Dynamics Cycle", () => cyclePianoDynamics(), true, "Piano");
midiLearn?.registerTarget?.($("pianoTimbreCycleBtn"), "piano:cycleTimbre", "Piano Timbre Cycle", () => cyclePianoTimbre(), true, "Piano");

// ---------- Seções e layers ----------
function setOn(section, on) {
  console.log("setOn", section, on);
  state.on[section] = on;
  const btn = document.querySelector(`[data-on="${section}"]`);
  if (btn) {
    btn.classList.toggle("on", on);
    btn.setAttribute("aria-pressed", on);
  }
  const activeTab = document.querySelector(".syn-tab-btn.on")?.dataset.synTab || "synth";
  const secEl = document.querySelector(`[data-section="${section}"]`) || document.querySelector(`.m-synth`);
  if (secEl && (section === "synth" || section === "strings")) {
    secEl.classList.toggle("off", !state.on[activeTab]);
    document.querySelector('.syn-view-pane[data-tab-pane="synth"]')?.classList.toggle("off", !state.on.synth);
    document.querySelector('.syn-view-pane[data-tab-pane="strings"]')?.classList.toggle("off", !state.on.strings);
  } else if (secEl) {
    secEl.classList.toggle("off", !on);
  }
  if (!on) {
    if (section === "organ") organApi.allOff();
    else if (section === "synth") { synthApi.sustain(false); synthApiB.sustain(false); synthApi.allOff(); synthApiB.allOff(); sampler.setActive?.(false); }
    else if (section === "strings") { strings.sustain(false); strings.B.sustain(false); strings.allOff(); strings.B.allOff(); strings.setActive?.(false); strings.B.setActive?.(false); }
    else { piano.sustain(false); piano.B.sustain(false); piano.allOff(); piano.B.allOff(); piano.setActive?.(false); piano.B.setActive?.(false); }
  } else {
    if (section === "piano") { piano.setActive?.(true); piano.B.setActive?.(true); }
    else if (section === "strings") { strings.setActive?.(true); strings.B.setActive?.(true); }
    else if (section === "synth") { sampler.setActive?.(true); }
  }
  nativeBridge.send("sectionOn", { section, on });
  oled(null, null, layerSummary());
  refreshLayers();
}
document.querySelectorAll("[data-on]").forEach((b) => b.addEventListener("click", () => setOn(b.dataset.on, !state.on[b.dataset.on])));

// A/B: botão de outra layer passa a editá-la (e liga se estava desligada); o botão em foco liga/desliga.
function clickLayer(sec, L) {
  if (state.focus[sec] !== L) {
    state.focus[sec] = L;
    if (!layers.get(sec, L).on) layers.set(sec, L, { on: true });
  } else {
    layers.set(sec, L, { on: !layers.get(sec, L).on });
  }
  refreshLayers();
  if (sec === "piano") { renderPianoList(); renderPianoPresetSelector(state.focus.piano || "A"); }
  if (sec === "strings") renderStringsList();
}
document.querySelectorAll(".lbtn").forEach((b) => b.addEventListener("click", () => clickLayer(b.dataset.lsec, b.dataset.layer)));

function setLayerOct(sec, L, v) {
  const o = Math.max(-2, Math.min(2, v));
  layers.set(sec, L, { octave: o });
  if (segLOct[`${sec}:${L}`]) segLOct[`${sec}:${L}`].set(segSigned(o), `Oitava da layer ${L} ${signed(o)}`);
}
document.querySelectorAll("[data-loct]").forEach((b) => b.addEventListener("click", () => {
  const [s, L, d] = b.dataset.loct.split(":");
  allNotesOff();
  setLayerOct(s, L, layers.get(s, L).octave + +d);
}));

function setZone(sec, L, z) {
  layers.set(sec, L, { zone: z });
  document.querySelectorAll(`[data-zone="${sec}:${L}"] button`).forEach((b) => {
    const on = b.dataset.z === z;
    b.classList.toggle("on", on);
    b.setAttribute("aria-checked", on);
  });
  refreshLayers();
}
document.querySelectorAll("[data-zone] button").forEach((b) => b.addEventListener("click", () => {
  const [s, L] = b.closest("[data-zone]").dataset.zone.split(":");
  allNotesOff();
  setZone(s, L, b.dataset.z);
}));

function refreshLayers() {
  for (const s of SECTIONS) {
    const el = document.querySelector(`[data-section="${s}"]`) || document.querySelector(`.m-synth`);
    if (!el) continue;
    el.dataset.focus = state.focus[s];
    el.querySelectorAll(`.lbtn[data-lsec="${s}"]`).forEach((b) => {
      const on = layers.get(s, b.dataset.layer).on;
      b.classList.toggle("on", on);
      b.classList.toggle("focus", b.dataset.layer === state.focus[s]);
      b.setAttribute("aria-pressed", on);
    });
  }
  $("loadLabel").textContent = state.focus.piano === "B" ? "Load (B)" : "Load";
  if ($("stringsLoadLabel")) $("stringsLoadLabel").textContent = state.focus.strings === "B" ? "Load (B)" : "Load";
  refreshSplit();
  oledStatus();
}

// ---------- Split ----------
const anySplit = () => SECTIONS.some((s) => state.on[s] && LAYERS.some((L) => layers.get(s, L).on && layers.get(s, L).zone !== "all"));
const MINI_LO = 24, MINI_HI = 107; // C1…B7, como o mini-teclado do nativo
function buildMiniKeys() {
  const el = $("miniKeys");
  let html = "";
  for (let n = MINI_LO; n <= MINI_HI; n++) html += `<i class="${[1, 3, 6, 8, 10].includes(n % 12) ? "b" : "w"}" data-n="${n}"></i>`;
  el.innerHTML = html + `<u class="mk-mark"></u>`;
  el.addEventListener("click", (e) => { const k = e.target.closest("[data-n]"); if (k) setSplit(+k.dataset.n); });
  el.addEventListener("keydown", (e) => {
    const d = { ArrowLeft: -1, ArrowRight: 1, ArrowDown: -1, ArrowUp: 1 }[e.key];
    if (d) { e.preventDefault(); setSplit(layers.split() + d); }
  });
}
function setSplit(n) {
  allNotesOff();
  layers.setSplit(n);
  armSplit(false);
  refreshSplit();
  oled(null, `Split em ${noteName(layers.split())}`, null, 0);
}
function armSplit(on) {
  state.splitArmed = on;
  $("splitSet").classList.toggle("armed", on);
  $("splitSet").classList.toggle("on", on);
  nativeBridge.send("routing", { directMidi: !on && document.documentElement.dataset.skin !== "fantom" });
}
function refreshSplit() {
  const n = layers.split();
  segSplit.set(String(n), `Split ${noteName(n)}`);
  const mk = $("miniKeys");
  mk.setAttribute("aria-valuenow", n);
  mk.setAttribute("aria-valuetext", noteName(n));
  mk.style.setProperty("--split", (n - MINI_LO) / (MINI_HI - MINI_LO + 1));
  mk.querySelectorAll("[data-n]").forEach((k) => k.classList.toggle("upper", +k.dataset.n >= n));
  // Marcador sobre o teclado grande: só quando alguma layer ligada usa zona.
  const mark = $("splitMark");
  const key = document.querySelector(`#keyboard [data-note="${n}"]`);
  mark.hidden = !anySplit() || !key;
  if (key) mark.style.left = `${key.offsetLeft}px`;
  oledStatus?.();
}
$("splitDown").addEventListener("click", () => setSplit(layers.split() - 1));
$("splitUp").addEventListener("click", () => setSplit(layers.split() + 1));
$("splitSet").addEventListener("click", () => { armSplit(!state.splitArmed); if (state.splitArmed) oled(null, "Toque a tecla do split", null, 0); });
buildMiniKeys();

// Oitava por seção e transpose global
function setOct(section, v) {
  state.oct[section] = Math.max(-3, Math.min(3, v));
  segOct[section].set(segSigned(state.oct[section]), `Oitava ${signed(state.oct[section])}`);
  nativeBridge.send("sectionOctave", { section, octave: state.oct[section] });
}
document.querySelectorAll("[data-oct]").forEach((b) => b.addEventListener("click", () => {
  const [s, d] = b.dataset.oct.split(":");
  allNotesOff();
  setOct(s, state.oct[s] + +d);
}));
function setTranspose(v) {
  allNotesOff();
  state.transpose = Math.max(-12, Math.min(12, v));
  segTrans.set(String(state.transpose), `Transpose ${signed(state.transpose)}`);
  nativeBridge.send("transpose", { value: state.transpose });
}
$("transDown").addEventListener("click", () => setTranspose(state.transpose - 1));
$("transUp").addEventListener("click", () => setTranspose(state.transpose + 1));
SECTIONS.forEach((s) => { setOct(s, 0); LAYERS.forEach((L) => setLayerOct(s, L, 0)); });
segTrans.set("0", "Transpose 0");

function setSustain(down) {
  state.sustain = down;
  $("sustainBtn").classList.toggle("on", down);
  $("sustainBtn").setAttribute("aria-pressed", down);
  if (down) {
    if (state.on.piano) { piano.sustain(true); piano.B.sustain(true); }
    if (state.on.synth) { synthApi.sustain(true); synthApiB.sustain(true); }
    if (state.on.strings) { strings.sustain(true); strings.B.sustain(true); }
  } else {
    piano.sustain(false);
    piano.B.sustain(false);
    synthApi.sustain(false);
    synthApiB.sustain(false);
    strings.sustain(false);
    strings.B.sustain(false);
  }
  oledStatus();
}
$("sustainBtn").addEventListener("click", () => setSustain(!state.sustain));
$("panicBtn").addEventListener("click", () => {
  allNotesOff();
  ws?.stopContinuousPad?.();
  setSustain(false);
  const b = $("panicBtn");
  b.classList.remove("flash");
  void b.offsetWidth;
  b.classList.add("flash"); // pisca o LED três vezes, como no nativo
});

// ---------- Notas ----------
const held = new Map(); // tecla física → [{ s, L, n }] enviadas
// Teclas físicas (tela, QWERTY, MIDI, pads) passam pelo arpejador / chord memory do layout Workstation.
let ws = null;
function keyOn(key, vel) { if (state.splitArmed || !ws) noteOn(key, vel); else ws.keyOn(key, vel); }
function keyOff(key) { if (!ws) noteOff(key); else ws.keyOff(key); }
const kb = mountKeyboard($("keyboard"), (n, v) => (v ? keyOn(n, v) : keyOff(n)));

let lastNoteOled = 0;
let pendingNoteOled = null;
let noteOledRaf = 0;
function scheduleNoteOled(key, vel) {
  const now = performance.now();
  const minGap = nativeBridge.active ? 90 : 120;
  if (nativeBridge.active && anyLoading()) return;
  if (now - lastNoteOled < minGap) return;
  lastNoteOled = now;
  pendingNoteOled = { key, vel };
  if (noteOledRaf) return;
  noteOledRaf = requestAnimationFrame(() => {
    noteOledRaf = 0;
    if (!pendingNoteOled) return;
    const { key: k, vel: v } = pendingNoteOled;
    pendingNoteOled = null;
    oled(null, `${noteName(k)} · vel ${v}`, null, v / 127);
  });
}
function noteOn(key, rawVel) {
  if (state.splitArmed) { setSplit(key); return; } // SPLIT + tecla
  noteOff(key);
  const vel = Math.max(1, Math.round(127 * Math.pow(rawVel / 127, state.curve)));
  const sent = [];
  for (const s of SECTIONS) {
    if (!state.on[s]) continue;
    for (const L of LAYERS) {
      if (!layers.isOn(s, L)) continue;
      const n = layers.target(s, L, key, key + state.transpose + state.oct[s] * 12);
      if (n == null || n < 0 || n > 127) continue;
      sent.push({ s, L, n });
      if (s === "organ") {
        organApi.noteOn(n, L === "B" ? 1 : 0);
      } else if (s === "piano") {
        pianoOf(L).noteOn?.(n, vel);
      } else if (s === "synth") {
        synthOf(L).noteOn?.(n, vel);
      } else if (s === "strings") {
        stringsOf(L).noteOn?.(n, vel);
      }
    }
  }
  held.set(key, sent);
  kb.show(key, true, vel);
  scheduleNoteOled(key, vel);
}

function noteOff(key) {
  const sent = held.get(key);
  if (!sent) return;
  for (const { s, L, n } of sent) {
    if (s === "organ") {
      organApi.noteOff(n, L === "B" ? 1 : 0);
    } else if (s === "piano") {
      pianoOf(L).noteOff?.(n);
    } else if (s === "synth") {
      synthOf(L).noteOff?.(n);
    } else if (s === "strings") {
      stringsOf(L).noteOff?.(n);
    }
  }
  held.delete(key);
  kb.show(key, false);
}

function allNotesOff() {
  for (const k of [...held.keys()]) noteOff(k);
  organApi.allOff();
  synthApi.allOff();
  synthApiB.allOff();
  strings.allOff();
  strings.B.allOff();
  piano.allOff();
  piano.B.allOff();
}

// Teclado do computador: duas fileiras a partir de C3 e C4; setas mudam a oitava do teclado.
const QWERTY = { z: 0, s: 1, x: 2, d: 3, c: 4, v: 5, g: 6, b: 7, h: 8, n: 9, j: 10, m: 11, ",": 12,
  q: 12, 2: 13, w: 14, 3: 15, e: 16, r: 17, 5: 18, t: 19, 6: 20, y: 21, 7: 22, u: 23, i: 24 };
let qwertyBase = 48;
addEventListener("keydown", (e) => {
  if (e.target.closest("input, textarea, [role=slider], [role=radio]") || e.metaKey || e.ctrlKey || e.altKey) return;
  if (e.key === " " && e.target.closest("button")) return; // espaço aciona o botão focado, não o sustain
  if (e.key === " ") { e.preventDefault(); if (!e.repeat) setSustain(true); return; }
  if (e.key === "ArrowLeft" || e.key === "ArrowRight") { allNotesOff(); qwertyBase = Math.max(24, Math.min(84, qwertyBase + (e.key === "ArrowLeft" ? -12 : 12))); return; }
  const off = QWERTY[e.key.toLowerCase()];
  if (off == null || e.repeat) return;
  keyOn(qwertyBase + off, 96);
});
addEventListener("keyup", (e) => {
  if (e.key === " ") { if (!e.target.closest("button")) setSustain(false); return; }
  const off = QWERTY[e.key.toLowerCase()];
  if (off != null) keyOff(qwertyBase + off);
});

// Pitch stick e mod wheel (±2 semitons em piano e synth; mod = vibrato do synth + CC1 do piano), nas duas layers.
const BEND_RANGE = 2;
function sendBendDSP(x) {
  const v = Math.max(0, Math.min(16383, Math.round(8192 + x * 8191)));
  piano.pitchBend(v); piano.B.pitchBend(v);
  synthApi.bend(x * BEND_RANGE); synthApiB.bend(x * BEND_RANGE);
  strings.pitchBend(v); strings.B.pitchBend(v);
}
function sendModDSP(m) {
  piano.modWheel(m); piano.B.modWheel(m);
  synthApi.mod(m); synthApiB.mod(m);
  strings.modWheel(m); strings.B.modWheel(m);
}
const wheels = mountWheels($("wheels"), sendBendDSP, sendModDSP);
function setBend(x) {
  wheels.setBend(x);
}
function setMod(m) {
  wheels.setMod(m);
}

// Gerenciamento completo de Áudio e MIDI nativo macOS (CoreAudio + CoreMIDI)
audioMidi = mountAudioMidi({
  button: $("audioMidiBtn"),
  dialog: $("audioMidiModal"),
  midiLearn,
  keyOn,
  keyOff,
  onNativeNoteVisual: (k, vel) => {
    if (vel > 0) {
      kb.show(k, true, vel);
      if (state.on.piano && !anyLoading()) {
        const now = performance.now();
        if (now - lastNoteOled >= 90) {
          lastNoteOled = now;
          oled(null, `${noteName(k)} · vel ${vel}`, null, vel / 127);
        }
      }
    } else {
      kb.show(k, false);
    }
  },
  onNativeSustainVisual: (down) => {
    state.sustain = down;
    $("sustainBtn").classList.toggle("on", down);
    $("sustainBtn").setAttribute("aria-pressed", down);
    oledStatus();
  },
  onNativeModVisual: (m) => wheels.setMod(m, true),
  onNativeBendVisual: (b) => wheels.setBend(b, true),
  setSustain,
  setMod,
  setBend,
  onProgramChange: (p) => {
    const btns = document.querySelectorAll("#programs .btn");
    if (btns[p]) btns[p].click();
  },
  allNotesOff: () => { allNotesOff(); ws?.stopContinuousPad?.(); },
  notify: oled,
  onPerfModeChange: (mode) => {
    fx.setReverbEngine?.(mode === "live" ? "compact" : "conv");
    synthApi.setQuality?.(mode);
    synthApiB.setQuality?.(mode);
    piano.setQuality?.(mode);
    piano.B.setQuality?.(mode);
    strings.setQuality?.(mode);
    strings.B.setQuality?.(mode);
    sampler.setQuality?.(mode);
  }
});

// ---------- Pianos (SF2 e arquivos Nord / Fantom / WAV) ----------
// Etiqueta = formato do arquivo (sem nome de marca na interface).
const EXT = /\.(sf2|sf3|sfz|npno|nsmp|nsmp3|nsmp4|svz|wav|aif|aiff|flac|ogg|mp3)$/i;
const tag = (s) => {
  const m = String(s?.name || "").match(EXT);
  return m ? m[1].toUpperCase() : "SF2";
};
function renderPianoPresetSelector(L = state.focus.piano || "A") {
  const sel = $("pianoPresetSel");
  if (!sel) return;
  const p = pianoOf(L);
  const list = p.presets?.() || [];
  if (list.length <= 1) {
    sel.hidden = true;
    sel.innerHTML = "";
    return;
  }
  const cur = p.currentPreset?.() || { bank: 0, preset: 0 };
  sel.innerHTML = list.map((it) => {
    const b = String(it.bank ?? 0).padStart(3, "0");
    const pr = String(it.preset ?? 0).padStart(3, "0");
    const selected = it.bank === cur.bank && it.preset === cur.preset ? " selected" : "";
    return `<option value="${it.bank}:${it.preset}"${selected}>B${b} P${pr} · ${it.name}</option>`;
  }).join("");
  sel.hidden = false;
}
$("pianoPresetSel")?.addEventListener("change", (e) => {
  const [b, p] = String(e.target.value || "0:0").split(":").map((n) => parseInt(n, 10) || 0);
  const L = state.focus.piano || "A";
  pianoOf(L).selectPreset?.(b, p);
  oled(null, `Bank ${b} · Preset ${p}`, layerSummary(), 0);
});
function renderPianoList() {
  const ul = $("pianoList");
  const L = state.focus.piano || "A";
  const list = pianoSounds[L] || [];
  const cur = loadedIndex[L];
  if (!list.length) {
    ul.innerHTML = `<li class="empty">Solte .sf2, .sf3, .sfz, .npno, .nsmp*, .ns4b, .wav, .aiff, .flac, .ogg ou .mp3 aqui</li>`;
    renderPianoPresetSelector(L);
    return;
  }
  ul.innerHTML = list.map((s, i) => {
    const clean = s.name.replace(EXT, "");
    const num = `${String(i + 1).padStart(2, "0")}:`;
    return `<li><button data-i="${i}" class="${i === cur ? "on" : ""}" title="${clean}"><span class="led"></span><span class="nm" data-num="${num}">${clean}</span></button></li>`;
  }).join("");
  renderPianoPresetSelector(L);
}
$("pianoList").addEventListener("click", (e) => { const b = e.target.closest("button[data-i]"); if (b) selectPiano(+b.dataset.i, state.focus.piano); });

const pianoLoading = { A: null, B: null };

async function selectPiano(i, L = "A", { preserveState = false } = {}) {
  const seq = ++pianoReqSeq[L];
  if (i < 0) {
    pianoLoading[L] = null;
    pianoOf(L).unload?.();
    loadedIndex[L] = -1;
    if (L === "A") state.pianoName = null;
    else state.pianoNameB = null;
    renderPianoList();
    if (!preserveState) oled(`Piano (${L}) sem timbre`, null, layerSummary(), 0);
    loadNoticeDone();
    return;
  }
  const list = pianoSounds[L] || [];
  const s = list[i];
  if (!s) {
    pianoLoading[L] = null;
    pianoOf(L).unload?.();
    loadedIndex[L] = -1;
    if (L === "A") state.pianoName = null;
    else state.pianoNameB = null;
    renderPianoList();
    loadNoticeDone();
    return;
  }
  loadedIndex[L] = i;
  if (L === "A") state.pianoName = s.name;
  else state.pianoNameB = s.name;
  renderPianoList();

  if (!hasPlayableSource(s)) {
    pianoLoading[L] = null;
    if (!preserveState) oled(s.name.replace(EXT, ""), "Reabra o arquivo no app Mac", layerSummary(), 0);
    loadNoticeDone();
    return;
  }

  const targetPiano = pianoOf(L);
  const task = (async () => {
    let failed = false;
    try {
      const displayName = s.name.replace(EXT, "");
      loadNotice(displayName, "Carregando no motor C++…", 0.08);
      const src = await getSf2Source(s);
      if (seq !== pianoReqSeq[L]) return;
      if (!preserveState) oled(displayName, "Carregando no motor nativo C++…", null, 0.15);

      const loadedInfo = await targetPiano.load(src, (p) => {
        if (seq !== pianoReqSeq[L]) return;
        const pct = Math.round(p * 100);
        if (!preserveState) oled(null, `Carregando nativo… ${pct}%`, null, p);
        loadNotice(null, `Carregando nativo… ${pct}%`, Math.max(0.08, p));
      }, 0, 0);
      if (seq !== pianoReqSeq[L]) return;

      renderPianoPresetSelector(L);
      if (loadedInfo?.nativeRequired) {
        if (!preserveState) oled(displayName, "Áudio nativo C++ (app macOS/Windows)", layerSummary(), 0);
        return;
      }
      const presetCount = loadedInfo?.presets?.length ?? 0;
      const presetNote = presetCount > 1 ? `${presetCount} presets disponíveis` : "Pronto (nativo C++)";
      if (!preserveState) oled(displayName, presetNote, layerSummary(), 0);
    } catch (err) {
      if (seq !== pianoReqSeq[L]) return;
      console.error(err);
      failed = true;
      renderPianoPresetSelector(L);
      oled(s.name.replace(EXT, ""), "Falha ao carregar", String(err.message || err), 0);
      loadNoticeFail(String(err.message || err));
    } finally {
      if (pianoLoading[L] === task) pianoLoading[L] = null;
      if (!failed && seq === pianoReqSeq[L]) loadNoticeDone();
    }
  })();
  pianoLoading[L] = task;
}

// Envia o arquivo original diretamente ao motor nativo C++ (sem conversão on-the-fly em JS para SF2/SF3/SFZ/NPNO/NSMP/SVZ/WAV/AIFF/FLAC/OGG/MP3).
async function getSf2Source(s) {
  if (!hasPlayableSource(s)) {
    throw new Error(`Arquivo "${s.name}" não está vinculado localmente.`);
  }
  if (s.fantom && !nativeBridge.active) return await fantomSource(s);
  return s.nativePath ? attachNativeSlice(s) : s;
}

async function persistConvertedNativeSf2(s, sf2Bytes, cacheKey) {
  if (!nativeBridge.active) return null;
  try {
    const res = await nativeBridge.request("cacheConvertedSf2", {
      name: s.name.replace(EXT, ".sf2"),
      key: cacheKey,
      base64: arrayBufferToBase64(sf2Bytes)
    });
    if (res?.path) {
      s.nativeConvertedPath = res.path;
      saveSoundListsState();
      return res.path;
    }
  } catch (err) {
    console.warn("Falha ao gravar cache convertido em disco macOS:", err);
  }
  return null;
}

// Arquivo Nord (.npno/.nsmp3/.nsmp4): convertido em SF2 com cache direto no SSD macOS (ConvertedCache).
async function nordSource(s) {
  if (s.converted) return s.converted;
  const fileBytes = await readSourceBytes(s);
  const cacheKey = await getHashCacheKey("nord", fileBytes);
  const diskCached = await checkNativeCachedPath(cacheKey);
  if (diskCached?.path) {
    s.nativeConvertedPath = diskCached.path;
    saveSoundListsState();
    s.converted = attachNativeSlice({ name: s.name.replace(/\.(npno|nsmp|nsmp3|nsmp4)$/i, ".sf2"), size: diskCached.size, nativePath: diskCached.path });
    s.size = diskCached.size || s.size;
    return s.converted;
  }
  oled(s.name.replace(/\.(npno|nsmp|nsmp3|nsmp4)$/i, ""), "Convertendo Nord → SF2…", null, 0);
  loadNotice(s.name.replace(/\.(npno|nsmp|nsmp3|nsmp4)$/i, ""), "Convertendo o arquivo…", 0.05);
  const { nordToSf2 } = await import("./nord.js");
  const bytes = new Uint8Array(fileBytes);
  const out = await nordToSf2(bytes, { onProgress: (p) => {
    oled(null, `Convertendo Nord → SF2… ${Math.round(p * 100)}%`, null, p);
    loadNotice(null, `Convertendo o arquivo… ${Math.round(p * 100)}%`, p);
  } });
  const blob = new Blob([out.sf2], { type: "audio/x-soundfont" });
  const nativePath = await persistConvertedNativeSf2(s, out.sf2, cacheKey);
  s.converted = attachNativeSlice({ name: `${out.name}.sf2`, size: blob.size, file: blob, nativePath, slice: (a, b) => blob.slice(a, b) });
  s.size = blob.size;
  return s.converted;
}

// Arquivo WAV (.wav): convertido em SF2 com cache direto no SSD macOS (ConvertedCache).
async function wavSource(s) {
  if (s.converted) return s.converted;
  const fileBytes = await readSourceBytes(s);
  const cacheKey = await getHashCacheKey("wav", fileBytes);
  const diskCached = await checkNativeCachedPath(cacheKey);
  if (diskCached?.path) {
    s.nativeConvertedPath = diskCached.path;
    saveSoundListsState();
    s.converted = attachNativeSlice({ name: s.name.replace(/\.wav$/i, ".sf2"), size: diskCached.size, nativePath: diskCached.path });
    s.size = diskCached.size || s.size;
    return s.converted;
  }
  oled(s.name.replace(/\.wav$/i, ""), "Convertendo WAV → SF2…", null, 0);
  loadNotice(s.name.replace(/\.wav$/i, ""), "Convertendo o áudio…", 0.05);
  const { wavToSf2 } = await import("./wav.js");
  const bytes = new Uint8Array(fileBytes);
  const out = await wavToSf2(bytes, { name: s.name.replace(/\.wav$/i, ""), onProgress: (p) => {
    oled(null, `Convertendo WAV → SF2… ${Math.round(p * 100)}%`, null, p);
    loadNotice(null, `Convertendo o áudio… ${Math.round(p * 100)}%`, p);
  } });
  const blob = new Blob([out.sf2], { type: "audio/x-soundfont" });
  const nativePath = await persistConvertedNativeSf2(s, out.sf2, cacheKey);
  s.converted = attachNativeSlice({ name: `${out.name}.sf2`, size: blob.size, file: blob, nativePath, slice: (a, b) => blob.slice(a, b) });
  s.size = blob.size;
  return s.converted;
}

// Multisample do Roland Fantom (.svz) com cache direto no SSD macOS (ConvertedCache).
async function fantomSource(s) {
  if (s.converted) return s.converted;
  const fileBytes = await readSourceBytes(s);
  const cacheKey = await getHashCacheKey("svz", fileBytes, s.tone);
  const diskCached = await checkNativeCachedPath(cacheKey);
  if (diskCached?.path) {
    s.nativeConvertedPath = diskCached.path;
    saveSoundListsState();
    s.converted = attachNativeSlice({ name: s.name.replace(/\.svz$/i, ".sf2"), size: diskCached.size, nativePath: diskCached.path });
    s.size = diskCached.size || s.size;
    return s.converted;
  }
  oled(s.name.replace(/\.svz$/i, ""), "Convertendo SVZ → SF2…", null, 0);
  loadNotice(s.name.replace(/\.svz$/i, ""), "Convertendo o arquivo…", 0.05);
  const { fantomToSf2 } = await import("./fantom.js");
  const bytes = new Uint8Array(fileBytes);
  const out = await fantomToSf2(bytes, { tone: s.tone, onProgress: (p) => {
    oled(null, `Convertendo SVZ → SF2… ${Math.round(p * 100)}%`, null, p);
    loadNotice(null, `Convertendo o arquivo… ${Math.round(p * 100)}%`, p);
  } });
  if (out.skipped.length) console.warn(`${s.name}: partials fora do SF2`, out.skipped);
  const blob = new Blob([out.sf2], { type: "audio/x-soundfont" });
  const nativePath = await persistConvertedNativeSf2(s, out.sf2, cacheKey);
  s.converted = attachNativeSlice({ name: `${out.name}.sf2`, size: blob.size, file: blob, nativePath, slice: (a, b) => blob.slice(a, b) });
  s.size = blob.size;
  return s.converted;
}

// Um item por tom que toque os multisamples do arquivo; se não der para ler, o arquivo inteiro.
async function fantomEntries(f) {
  const base = { size: f.size, file: f, fantom: true, slice: (a, b) => f.slice(a, b) };
  try {
    const { listSvzTones } = await import("./fantom.js");
    const tones = (await listSvzTones(f)).filter((t) => t.playable);
    if (tones.length > 1) return tones.map((t) => ({ ...base, name: `${f.name.replace(/\.svz$/i, "")} · ${t.name}.svz`, tone: t.index }));
  } catch (err) { console.warn(f.name, err); }
  return [{ ...base, name: f.name }];
}

const SOUND_LISTS_KEY = "labpiano.sound_lists.v2";

function serializeSoundItem(s) {
  return {
    name: s.name,
    size: s.size || 0,
    url: s.url ?? null,
    nativePath: s.nativePath ?? null,
    nativeConvertedPath: s.nativeConvertedPath ?? null,
    nord: !!s.nord,
    fantom: !!s.fantom,
    wav: !!s.wav,
    tone: s.tone ?? null
  };
}

function saveSoundListsState() {
  try {
    const data = {
      piano: {
        A: pianoSounds.A.map(serializeSoundItem),
        B: pianoSounds.B.map(serializeSoundItem),
      },
      strings: stringsSounds.map(serializeSoundItem),
      synth: synthSounds.map(serializeSoundItem),
    };
    localStorage.setItem(SOUND_LISTS_KEY, JSON.stringify(data));
  } catch (err) {
    console.warn("Erro ao salvar listas de timbres:", err);
  }
}

function restoreSoundListsState() {
  try {
    const raw = localStorage.getItem(SOUND_LISTS_KEY);
    if (!raw) return;
    const data = JSON.parse(raw);
    if (Array.isArray(data.piano)) {
      for (const item of data.piano) {
        if (item.name && !pianoSounds.A.some((s) => s.name === item.name)) pianoSounds.A.push(attachNativeSlice(item));
      }
    } else if (data.piano && typeof data.piano === "object") {
      if (Array.isArray(data.piano.A)) {
        for (const item of data.piano.A) {
          if (item.name && !pianoSounds.A.some((s) => s.name === item.name)) pianoSounds.A.push(attachNativeSlice(item));
        }
      }
      if (Array.isArray(data.piano.B)) {
        for (const item of data.piano.B) {
          if (item.name && !pianoSounds.B.some((s) => s.name === item.name)) pianoSounds.B.push(attachNativeSlice(item));
        }
      }
    }
    if (data.strings && Array.isArray(data.strings)) {
      for (const item of data.strings) {
        if (item.name && !stringsSounds.some((s) => s.name === item.name)) stringsSounds.push(attachNativeSlice(item));
      }
    }
    if (data.synth && Array.isArray(data.synth)) {
      for (const item of data.synth) {
        if (item.name && !synthSounds.some((s) => s.name === item.name)) synthSounds.push(attachNativeSlice(item));
      }
    }
  } catch (err) {
    console.warn("Erro ao restaurar listas de timbres:", err);
  }
}

const isNord = (name) => /\.(npno|nsmp|nsmp3|nsmp4)$/i.test(name);
const isNordBackup = (name) => /\.(ns4b|ns3fb|ns3b|ns2b|ne6b|ne5b|nl4b)$/i.test(name);
const isFantom = (name) => /\.svz$/i.test(name);
const isWav = (name) => /\.wav$/i.test(name);

function upsertSoundItem(targetList, item) {
  let i = targetList.findIndex((s) =>
    s.name === item.name &&
    ((item.nativePath && s.nativePath === item.nativePath) || s.size === item.size)
  );
  if (i < 0) {
    targetList.push({ ...item });
    i = targetList.length - 1;
  } else {
    if (item.nativePath) targetList[i].nativePath = item.nativePath;
    if (item.file) {
      targetList[i].file = item.file;
      targetList[i].slice = item.slice;
    }
    targetList[i].size = item.size || targetList[i].size;
    attachNativeSlice(targetList[i]);
  }
  return i;
}

function makeSoundEntryFromBackupItem(e) {
  const base = {
    name: e.name,
    size: e.size || 0,
    nord: isNord(e.name),
    fantom: isFantom(e.name),
    wav: isWav(e.name),
  };
  if (e.path) {
    return attachNativeSlice({ ...base, nativePath: e.path });
  }
  if (e.file) {
    return { ...base, file: e.file, slice: (a, b) => e.file.slice(a, b) };
  }
  return attachNativeSlice(base);
}

function applyExtractedNordBackup(res, targetModule = "piano", pianoLayer = "A") {
  const entries = Array.isArray(res?.entries) ? res.entries : [];
  const pianoItems = entries.filter((e) => e.kind === "piano");
  const sampleItems = entries.filter((e) => e.kind !== "piano");

  let firstPianoIdx = -1;
  let firstStringsIdx = -1;
  let firstSynthIdx = -1;

  for (const e of pianoItems) {
    const idx = upsertSoundItem(pianoSounds[pianoLayer], makeSoundEntryFromBackupItem(e));
    if (firstPianoIdx < 0) firstPianoIdx = idx;
  }
  for (const e of sampleItems) {
    const sIdx = upsertSoundItem(stringsSounds, makeSoundEntryFromBackupItem(e));
    if (firstStringsIdx < 0) firstStringsIdx = sIdx;
    const synIdx = upsertSoundItem(synthSounds, makeSoundEntryFromBackupItem(e));
    if (firstSynthIdx < 0) firstSynthIdx = synIdx;
    if (targetModule === "piano" && pianoItems.length === 0) {
      const pIdx = upsertSoundItem(pianoSounds[pianoLayer], makeSoundEntryFromBackupItem(e));
      if (firstPianoIdx < 0) firstPianoIdx = pIdx;
    }
  }

  saveSoundListsState();
  renderPianoList();
  renderStringsList();
  renderSynthList();

  return {
    pianoCount: pianoItems.length,
    sampleCount: sampleItems.length,
    programCount: Number(res?.programCount) || 0,
    firstPianoIdx,
    firstStringsIdx,
    firstSynthIdx,
  };
}

async function addNativePickedEntries(picked, module = "piano", layer = null) {
  if (!Array.isArray(picked) || !picked.length) return;
  const pianoLayer = layer || state.focus.piano || "A";
  const targetList = module === "piano" ? pianoSounds[pianoLayer] : (module === "strings" ? stringsSounds : synthSounds);
  let first = -1;
  let firstBackupSummary = null;

  for (const f of picked) {
    if (isNordBackup(f.name)) {
      const label = f.name.replace(/\.(ns4b|ns3fb|ns3b|ns2b|ne6b|ne5b|nl4b)$/i, "");
      oled(label, "Extraindo backup Nord…", null, 0.15);
      loadNotice(label, "Extraindo backup Nord (.ns4b)…", 0.25);
      const res = await nativeBridge.request("extractNordBackup", { name: f.name, path: f.path });
      if (!res?.ok) {
        const errMsg = res?.error || "Falha ao abrir arquivo de backup Nord.";
        oled(label, "Erro ao abrir backup", errMsg, 0);
        loadNoticeFail(errMsg);
        continue;
      }
      const sum = applyExtractedNordBackup(res, module, pianoLayer);
      firstBackupSummary = { label, ...sum };
      if (first < 0) {
        if (module === "piano" && sum.firstPianoIdx >= 0) first = sum.firstPianoIdx;
        else if (module === "strings" && sum.firstStringsIdx >= 0) first = sum.firstStringsIdx;
        else if (module === "synth" && sum.firstSynthIdx >= 0) first = sum.firstSynthIdx;
      }
      continue;
    }

    const entry = attachNativeSlice({
      name: f.name,
      size: f.size || 0,
      nativePath: f.path,
      nord: isNord(f.name),
      fantom: isFantom(f.name),
      wav: isWav(f.name),
    });
    const i = upsertSoundItem(targetList, entry);
    if (first < 0) first = i;
  }

  saveSoundListsState();
  if (module === "piano") renderPianoList();
  else if (module === "strings") renderStringsList();
  else if (module === "synth") renderSynthList();

  if (first >= 0) {
    if (module === "piano") await selectPiano(first, pianoLayer);
    else if (module === "strings") await selectStrings(first, state.focus.strings);
    else if (module === "synth") await selectSynthSound(first);
  } else if (firstBackupSummary?.pianoCount > 0 && firstBackupSummary.firstPianoIdx >= 0) {
    await selectPiano(firstBackupSummary.firstPianoIdx, pianoLayer);
  } else if (firstBackupSummary?.sampleCount > 0 && firstBackupSummary.firstStringsIdx >= 0) {
    await selectStrings(firstBackupSummary.firstStringsIdx, state.focus.strings);
  }

  if (firstBackupSummary) {
    const total = firstBackupSummary.pianoCount + firstBackupSummary.sampleCount;
    if (total === 0) {
      const msg = firstBackupSummary.programCount > 0
        ? `${firstBackupSummary.programCount} programas (.ns4p) sem .npno/.nsmp`
        : "Nenhum timbre .npno/.nsmp encontrado no backup";
      oled(firstBackupSummary.label, msg, layerSummary(), 0);
      loadNoticeDone();
    } else {
      oled(
        `${firstBackupSummary.label} (Backup)`,
        `${firstBackupSummary.pianoCount} pianos · ${firstBackupSummary.sampleCount} samples`,
        layerSummary(),
        0
      );
    }
  }
}

async function openSoundPicker(module = "piano") {
  if (!access.full) { lockedNotice(access, "Abrir outros SF2"); return; }
  const pianoLayer = module === "piano" ? (state.focus.piano || "A") : null;
  if (nativeBridge.active) {
    try {
      const picked = await nativeBridge.request("pickSoundFiles", { module });
      await addNativePickedEntries(picked, module, pianoLayer);
    } catch (err) {
      console.warn("Picker nativo macOS falhou, usando seletor padrão:", err);
    }
    return;
  }
  const inputId = module === "piano" ? "fileInput" : (module === "strings" ? "stringsFileInput" : "synthFileInput");
  $(inputId)?.click();
}

async function addFiles(files, module = "piano", layer = null) {
  if (!access.full) { lockedNotice(access, "Abrir outros SF2"); return; }
  const pianoLayer = layer || state.focus.piano || "A";
  files = [...files]; // o FileList do drop/input pode esvaziar depois do primeiro await
  let first = -1; // o arquivo aberto (or o primeiro de vários) vai para a layer em foco
  let firstBackupSummary = null;

  for (const f of files) {
    if (isNordBackup(f.name)) {
      const label = f.name.replace(/\.(ns4b|ns3fb|ns3b|ns2b|ne6b|ne5b|nl4b)$/i, "");
      oled(label, "Extraindo backup Nord…", null, 0.1);
      loadNotice(label, "Extraindo backup Nord (.ns4b)…", 0.15);
      try {
        const { extractNordBackup } = await import("./nord.js");
        const res = await extractNordBackup(f, {
          onProgress: (p) => {
            const pct = Math.round(p * 100);
            oled(null, `Extraindo backup… ${pct}%`, null, p);
            loadNotice(null, `Extraindo backup… ${pct}%`, Math.max(0.1, p));
          },
        });
        const sum = applyExtractedNordBackup(res, module, pianoLayer);
        firstBackupSummary = { label, ...sum };
        if (first < 0) {
          if (module === "piano" && sum.firstPianoIdx >= 0) first = sum.firstPianoIdx;
          else if (module === "strings" && sum.firstStringsIdx >= 0) first = sum.firstStringsIdx;
          else if (module === "synth" && sum.firstSynthIdx >= 0) first = sum.firstSynthIdx;
        }
      } catch (err) {
        console.error(err);
        const msg = String(err?.message || err || "Falha ao extrair backup Nord");
        oled(label, "Erro no backup Nord", msg, 0);
        loadNoticeFail(msg);
      }
      continue;
    }

    if (!EXT.test(f.name)) continue;
    const entries = (isFantom(f.name) && !nativeBridge.active)
      ? await fantomEntries(f)
      : [{ name: f.name, size: f.size, file: f, nord: isNord(f.name), fantom: isFantom(f.name), wav: isWav(f.name), slice: (a, b) => f.slice(a, b) }];
    for (const e of entries) {
      const targetList = module === "piano" ? pianoSounds[pianoLayer] : (module === "strings" ? stringsSounds : synthSounds);
      const i = upsertSoundItem(targetList, e);
      if (first < 0) first = i;
    }
  }
  saveSoundListsState();
  if (module === "piano") renderPianoList();
  else if (module === "strings") renderStringsList();
  else if (module === "synth") renderSynthList();

  if (first >= 0) {
    if (module === "piano") await selectPiano(first, pianoLayer);
    else if (module === "strings") await selectStrings(first, state.focus.strings);
    else if (module === "synth") await selectSynthSound(first);
  } else if (firstBackupSummary?.pianoCount > 0 && firstBackupSummary.firstPianoIdx >= 0) {
    await selectPiano(firstBackupSummary.firstPianoIdx, pianoLayer);
  } else if (firstBackupSummary?.sampleCount > 0 && firstBackupSummary.firstStringsIdx >= 0) {
    await selectStrings(firstBackupSummary.firstStringsIdx, state.focus.strings);
  }

  if (firstBackupSummary) {
    const total = firstBackupSummary.pianoCount + firstBackupSummary.sampleCount;
    if (total === 0) {
      const msg = firstBackupSummary.programCount > 0
        ? `${firstBackupSummary.programCount} programas (.ns4p) sem .npno/.nsmp`
        : "Nenhum timbre .npno/.nsmp encontrado no backup";
      oled(firstBackupSummary.label, msg, layerSummary(), 0);
      loadNoticeDone();
    } else {
      oled(
        `${firstBackupSummary.label} (Backup)`,
        `${firstBackupSummary.pianoCount} pianos · ${firstBackupSummary.sampleCount} samples`,
        layerSummary(),
        0
      );
    }
  }
}

// Arquivos servidos pelo serve.mjs (pasta de SF2 configurada), lidos por Range sob demanda.
// O leitor só usa source.slice(a, b).arrayBuffer(), igual para File e para URL.
const urlSound = (name, size, url) => ({
  name, size, url, nord: isNord(name), fantom: isFantom(name), wav: isWav(name),
  slice: (a, b) => ({ arrayBuffer: () => fetch(url, { headers: { Range: `bytes=${a}-${b - 1}` } }).then((r) => r.arrayBuffer()) }),
});

async function loadServerSounds() {
  restoreSoundListsState();
  if (nativeBridge.active) {
    try {
      const lib = await nativeBridge.request("getLocalLibrary", {});
      const merge = (items, target) => {
        if (!Array.isArray(items)) return;
        for (const s of items) {
          const entry = attachNativeSlice({
            name: s.name,
            size: s.size || 0,
            nativePath: s.path,
            nord: isNord(s.name),
            fantom: isFantom(s.name),
            wav: isWav(s.name),
          });
          const existing = target.find((x) => x.name === s.name);
          if (!existing) target.push(entry);
          else {
            existing.nativePath = s.path;
            existing.size = s.size || existing.size;
            attachNativeSlice(existing);
          }
        }
      };
      merge(lib?.piano, pianoSounds.A);
      merge(lib?.strings, stringsSounds);
      merge(lib?.synth, synthSounds);
    } catch (err) {
      console.warn("Erro ao ler biblioteca local macOS:", err);
    }
  } else {
    try {
      const res = await fetch("api/sounds");
      if (res.ok) {
        const list = await res.json();
        if (Array.isArray(list)) {
          for (const s of list) {
            if (!pianoSounds.A.some((x) => x.name === s.name)) {
              pianoSounds.A.push(urlSound(s.name, s.size, `sounds/${encodeURIComponent(s.name)}`));
            }
          }
        }
      }
    } catch { /* sem servidor de sons: arrastar arquivos */ }
  }
  saveSoundListsState();
  renderPianoList();
  renderStringsList();
  renderSynthList();
}

// Tamanho de um SF2 remoto: HEAD (Content-Length) ou GET Range bytes=0-0 (Content-Range ".../TOTAL").
async function remoteSize(url) {
  try {
    const h = await fetch(url, { method: "HEAD" });
    const n = Number(h.headers.get("content-length"));
    if (h.ok && n > 1) return n;
  } catch { /* tenta o Range */ }
  const r = await fetch(url, { headers: { Range: "bytes=0-0" } });
  const total = Number(r.headers.get("content-range")?.split("/")[1]);
  r.body?.cancel().catch(() => {});
  if (total > 0) return total;
  throw new Error(`não consegui o tamanho de ${url}`);
}

// ?sf2=<url>&name=<nome>: abre um SF2 específico (ex.: dentro do AmostraLab em /labpiano/).
async function loadUrlParamSound() {
  const q = new URLSearchParams(location.search);
  const url = q.get("sf2");
  if (!url) return false;
  if (!access.full) { lockedNotice(access, "Abrir outros SF2"); return false; }
  const file = decodeURIComponent(url.split(/[?#]/)[0].split("/").pop() || "piano.sf2");
  const name = q.get("name") || file;
  try {
    const sound = urlSound(name, await remoteSize(url), url);
    pianoSounds.A.unshift(sound);
    renderPianoList();
    selectPiano(0, "A");
  } catch (err) {
    oled(name, "Erro ao abrir o SF2", String(err.message || err), 0);
    loadNoticeFail(String(err.message || err));
  }
  return true;
}

// ---------- Synth no modo Sample: um SF2 do usuário (pads, cordas…) na layer A do Synth ----------
// A biblioteca é independente para cada módulo.
let synthIndex = -1;
let synthPresets = [];
let synthPreset = 0;

function synthLcd(name, sub, progress) {}
function renderSynthList() {
  const ul = $("synthList");
  if (!ul) return;
  const list = synthSounds.map((s, i) => [s, i]).filter(([s]) => !s.nord && !s.fantom);
  if (!list.length) { ul.innerHTML = `<li class="empty">Nenhum SF2</li>`; return; }
  ul.innerHTML = list.map(([s, i]) => `<li><button data-i="${i}" class="${i === synthIndex ? "on" : ""}"><span class="led"></span><span class="nm">${s.name.replace(/\.sf2$/i, "")}</span></button></li>`).join("");
}
function showSynthPreset() {
  const p = synthPresets[synthPreset];
}
function selectSynthSound(i, { preserveState = false, presetIndex = null } = {}) {
  const seq = ++synthReqSeq;
  if (i < 0) {
    synthLoading = null;
    sampler.unload?.();
    synthIndex = -1;
    synthPresets = [];
    synthPreset = 0;
    state.synthName = null;
    renderSynthList();
    showSynthPreset();
    if (!preserveState) oled("Synth sem timbre", null, layerSummary(), 0);
    loadNoticeDone();
    return;
  }
  const s = synthSounds[i];
  if (!s) {
    synthLoading = null;
    sampler.unload?.();
    synthIndex = -1;
    synthPresets = [];
    synthPreset = 0;
    state.synthName = null;
    renderSynthList();
    showSynthPreset();
    loadNoticeDone();
    return;
  }
  synthIndex = i;
  state.synthName = s.name;
  renderSynthList();

  if (!hasPlayableSource(s)) {
    synthLoading = null;
    if (!preserveState) oled(s.name.replace(EXT, ""), "Reabra o arquivo no app Mac", layerSummary(), 0);
    loadNoticeDone();
    return;
  }

  const applySynthLoaded = (info) => {
    synthPresets = info?.presets || [];
    if (typeof presetIndex === "number" && synthPresets[presetIndex]) {
      synthPreset = presetIndex;
      sampler.selectPreset(synthPresets[synthPreset].bank, synthPresets[synthPreset].num);
    } else {
      synthPreset = Math.max(0, synthPresets.findIndex((p) => p.bank === info?.preset?.bank && p.num === info?.preset?.num));
    }
    showSynthPreset();
    if (!preserveState) {
      selectors.osc.set("sample");
      if (!state.on.synth) setOn("synth", true);
    }
  };

  if (s && (sampler.isInMemory?.(s) || (s.converted && sampler.isInMemory?.(s.converted)))) {
    try {
      const src = s.converted || s;
      sampler.load(src).then((info) => {
        if (seq !== synthReqSeq) return;
        applySynthLoaded(info);
        loadNoticeDone();
      });
      return;
    } catch (err) {
      console.warn("Falha no carregamento em memória do Synth:", err);
    }
  }

  const task = (async () => {
    let failed = false;
    try {
      loadNotice(s.name.replace(EXT, ""), "Carregando o som…", 0.08);
      const src = await getSf2Source(s);
      if (seq !== synthReqSeq) return;
      const info = await sampler.load(src, (p) => {
        if (seq !== synthReqSeq) return;
        loadNotice(null, `Carregando o som… ${Math.round(p * 100)}%`, Math.max(0.08, p));
      });
      if (seq !== synthReqSeq) return;
      applySynthLoaded(info);
      if (info?.nativeRequired && !preserveState) {
        oled(s.name.replace(EXT, ""), "Áudio nativo C++ (app macOS/Windows)", layerSummary(), 0);
      }
    } catch (err) {
      if (seq !== synthReqSeq) return;
      failed = true;
      console.error(err);
      loadNoticeFail(String(err.message || err));
    } finally {
      if (synthLoading === task) synthLoading = null;
      if (!failed && seq === synthReqSeq) loadNoticeDone();
    }
  })();
  synthLoading = task;
}
function stepSynthPreset(d) {
  if (synthPresets.length < 2) return;
  synthPreset = (synthPreset + d + synthPresets.length) % synthPresets.length;
  const p = synthPresets[synthPreset];
  sampler.selectPreset(p.bank, p.num);
  showSynthPreset();
}
$("synthLoadBtn")?.addEventListener("click", () => openSoundPicker("synth"));
$("synthRemoveBtn")?.addEventListener("click", removeSelectedSynth);
$("synthFileInput")?.addEventListener("change", (e) => {
  if (e.target.files.length) {
    addFiles(e.target.files, "synth");
    e.target.value = "";
  }
});

function removeSelectedSynth() {
  const idx = synthIndex;
  if (idx < 0 || !synthSounds[idx]) {
    oled("Synth", "Nenhum timbre selecionado", layerSummary());
    return;
  }
  const removedSound = synthSounds[idx];
  synthSounds.splice(idx, 1);

  sampler.remove?.(removedSound);
  if (removedSound.converted) sampler.remove?.(removedSound.converted);

  if (synthIndex === idx) {
    sampler.unload?.();
    synthIndex = -1;
    state.synthName = null;
  } else if (synthIndex > idx) {
    synthIndex--;
  }

  saveSoundListsState();
  renderSynthList();
  oled("Synth removido", removedSound.name.replace(EXT, ""), layerSummary());
}

// ?synth=<url>&synthName=<nome>: abre um SF2 direto no Synth (ex.: um pad da biblioteca do AmostraLab).
async function loadUrlParamSynth() {
  const q = new URLSearchParams(location.search);
  const url = q.get("synth");
  if (!url || !access.full) return;
  const name = q.get("synthName") || decodeURIComponent(url.split(/[?#]/)[0].split("/").pop() || "synth.sf2");
  try {
    const sound = urlSound(name, await remoteSize(url), url);
    synthSounds.push(sound);
    renderSynthList();
    selectSynthSound(synthSounds.length - 1);
  } catch (err) {
    synthLcd(name, "Erro ao abrir o SF2", 0);
  }
}
renderSynthList();
showSynthPreset();

// ---------- Seção Strings: leitor de amostras e SF2 ----------
const loadedStringsIndex = { A: -1, B: -1 };
const stringsLoadingState = { A: null, B: null };

function renderStringsList() {
  const ul = $("stringsList");
  if (!ul) return;
  const L = state.focus.strings || "A";
  const cur = loadedStringsIndex[L];
  const none = L === "B" ? `<li><button data-i="-1" class="${cur < 0 ? "on" : ""}"><span class="led"></span><span class="nm">Nenhum</span></button></li>` : "";
  if (!stringsSounds.length && !none) { ul.innerHTML = `<li class="empty">Solte .sf2, .npno, .nsmp*, .ns4b ou .wav aqui</li>`; return; }
  ul.innerHTML = none + stringsSounds.map((s, i) => `<li><button data-i="${i}" class="${i === cur ? "on" : ""}" title="${s.name.replace(EXT, "")}"><span class="led"></span><span class="nm">${s.name.replace(EXT, "")}</span></button></li>`).join("");
}

async function selectStrings(i, L = "A", { preserveState = false } = {}) {
  const seq = ++stringsReqSeq[L];
  if (i < 0) {
    stringsLoadingState[L] = null;
    stringsOf(L).unload?.();
    loadedStringsIndex[L] = -1;
    if (L === "A") state.stringsName = null;
    else state.stringsNameB = null;
    renderStringsList();
    if (!preserveState) oled(`Strings (${L}) sem timbre`, null, layerSummary(), 0);
    loadNoticeDone();
    return;
  }
  const s = stringsSounds[i];
  if (!s) {
    stringsLoadingState[L] = null;
    stringsOf(L).unload?.();
    loadedStringsIndex[L] = -1;
    if (L === "A") state.stringsName = null;
    else state.stringsNameB = null;
    renderStringsList();
    loadNoticeDone();
    return;
  }
  loadedStringsIndex[L] = i;
  if (L === "A") state.stringsName = s.name;
  else state.stringsNameB = s.name;
  renderStringsList();

  if (!hasPlayableSource(s)) {
    stringsLoadingState[L] = null;
    if (!preserveState) oled(s.name.replace(EXT, ""), "Reabra o arquivo no app Mac", layerSummary(), 0);
    loadNoticeDone();
    return;
  }

  const targetStrings = stringsOf(L);
  const task = (async () => {
    let failed = false;
    try {
      const displayName = s.name.replace(EXT, "");
      loadNotice(displayName, "Carregando strings (C++)…", 0.08);
      const src = await getSf2Source(s);
      if (seq !== stringsReqSeq[L]) return;
      if (!preserveState) oled(displayName, "Carregando no motor nativo C++…", null, 0.15);
      const loadedInfo = await targetStrings.load(src, (p) => {
        if (seq !== stringsReqSeq[L]) return;
        const pct = Math.round(p * 100);
        if (!preserveState) oled(null, `Carregando strings… ${pct}%`, null, p);
        loadNotice(null, `Carregando strings… ${pct}%`, Math.max(0.08, p));
      });
      if (seq !== stringsReqSeq[L]) return;
      if (loadedInfo?.nativeRequired) {
        if (!preserveState) oled(displayName, "Áudio nativo C++ (app macOS/Windows)", layerSummary(), 0);
        return;
      }
      if (!preserveState && !state.on.strings) setOn("strings", true);
      if (!preserveState) oled(null, `Strings carregado: ${displayName}`, layerSummary(), 0);
    } catch (err) {
      if (seq !== stringsReqSeq[L]) return;
      failed = true;
      console.error(err);
      oled(s.name.replace(EXT, ""), "Falha ao carregar strings", String(err.message || err), 0);
      loadNoticeFail(String(err.message || err));
    } finally {
      if (stringsLoadingState[L] === task) stringsLoadingState[L] = null;
      if (!failed && seq === stringsReqSeq[L]) loadNoticeDone();
    }
  })();
  stringsLoadingState[L] = task;
}

$("stringsList")?.addEventListener("click", (e) => { const b = e.target.closest("button[data-i]"); if (b) selectStrings(+b.dataset.i, state.focus.strings); });
$("stringsLoadBtn")?.addEventListener("click", () => openSoundPicker("strings"));
$("stringsRemoveBtn")?.addEventListener("click", removeSelectedStrings);
$("stringsFileInput")?.addEventListener("change", (e) => { addFiles(e.target.files, "strings"); e.target.value = ""; });

function removeSelectedStrings() {
  const L = state.focus.strings || "A";
  const idx = loadedStringsIndex[L];
  if (idx < 0 || !stringsSounds[idx]) {
    oled("Strings", "Nenhum timbre selecionado", layerSummary());
    return;
  }
  const removedSound = stringsSounds[idx];
  stringsSounds.splice(idx, 1);

  strings.remove?.(removedSound);
  if (removedSound.converted) strings.remove?.(removedSound.converted);
  strings.B.remove?.(removedSound);
  if (removedSound.converted) strings.B.remove?.(removedSound.converted);

  if (loadedStringsIndex.A === idx) {
    strings.unload?.();
    loadedStringsIndex.A = -1;
    state.stringsName = null;
  } else if (loadedStringsIndex.A > idx) {
    loadedStringsIndex.A--;
  }

  if (loadedStringsIndex.B === idx) {
    strings.B.unload?.();
    loadedStringsIndex.B = -1;
    state.stringsNameB = null;
  } else if (loadedStringsIndex.B > idx) {
    loadedStringsIndex.B--;
  }

  saveSoundListsState();
  renderStringsList();
  oled("Strings removido", removedSound.name.replace(EXT, ""), layerSummary());
}

function setSynTab(targetTab) {
  if (!targetTab) return;
  document.querySelectorAll(".syn-tab-btn").forEach((b) => {
    const on = b.dataset.synTab === targetTab;
    b.classList.toggle("on", on);
    b.setAttribute("aria-selected", on);
  });
  document.querySelectorAll(".syn-view-pane").forEach((pane) => {
    const isTarget = pane.dataset.tabPane === targetTab;
    pane.classList.toggle("on", isTarget);
    pane.classList.toggle("off", !state.on[pane.dataset.tabPane]);
  });
  document.querySelectorAll(".m-synth .on-btn").forEach((onBtn) => {
    onBtn.style.display = onBtn.dataset.on === targetTab ? "" : "none";
  });
  const mSynth = document.querySelector(".m-synth");
  if (mSynth) mSynth.classList.toggle("off", !state.on[targetTab]);
}

// Alternador de abas Synth / Strings no painel
document.querySelectorAll(".syn-tab-btn").forEach((btn) => {
  btn.addEventListener("click", () => setSynTab(btn.dataset.synTab));
});

renderStringsList();

// Load / Remove: carrega e remove timbres na layer em foco (A ou B).
$("loadBtn").addEventListener("click", () => openSoundPicker("piano"));
$("removeBtn")?.addEventListener("click", removeSelectedPiano);
$("fileInput").addEventListener("change", (e) => { addFiles(e.target.files, "piano"); e.target.value = ""; });

function removeSelectedPiano() {
  const L = state.focus.piano || "A";
  const list = pianoSounds[L] || [];
  const idx = loadedIndex[L];
  if (idx < 0 || !list[idx]) {
    oled("Piano", "Nenhum timbre selecionado", layerSummary());
    return;
  }
  const removedSound = list[idx];
  list.splice(idx, 1);

  const targetPiano = pianoOf(L);
  targetPiano.remove?.(removedSound);
  if (removedSound.converted) targetPiano.remove?.(removedSound.converted);
  targetPiano.unload?.();
  loadedIndex[L] = -1;
  if (L === "A") state.pianoName = null;
  else state.pianoNameB = null;

  saveSoundListsState();
  renderPianoList();
  oled(`Piano (${L}) removido`, removedSound.name.replace(EXT, ""), layerSummary());
}
let dragDepth = 0;
addEventListener("dragenter", (e) => { e.preventDefault(); dragDepth++; $("drop").classList.add("show"); });
addEventListener("dragleave", () => { if (--dragDepth <= 0) { dragDepth = 0; $("drop").classList.remove("show"); } });
addEventListener("dragover", (e) => e.preventDefault());
addEventListener("drop", (e) => {
  e.preventDefault();
  dragDepth = 0;
  $("drop").classList.remove("show");
  let mod = "piano";
  const target = e.target;
  if (target && target.closest) {
    if (target.closest('#stringsList, [data-syn-tab="strings"], [data-tab-pane="strings"]')) {
      mod = "strings";
    } else if (target.closest('#synthList, [data-syn-tab="synth"], [data-tab-pane="synth"]')) {
      mod = "synth";
    }
  }
  addFiles(e.dataTransfer.files, mod);
});

// ---------- Programas ----------
const PROG_KEY = "labpiano.programs.v2";
const isLegacyDummyName = (val) => {
  if (!val) return false;
  const clean = String(val).replace(/\.[^.]+$/, "").trim().toLowerCase();
  return clean === "ballad ep2" || clean === "string" || clean === "strings";
};
const programs = (() => {
  try {
    const raw = JSON.parse(localStorage.getItem(PROG_KEY)) || [];
    const list = Array.from({ length: 8 }, (_, i) => raw[i] ?? null);
    let modified = false;
    const cleaned = list.map((p) => {
      if (!p) return null;
      if (isLegacyDummyName(p.piano)) { p.piano = null; modified = true; }
      if (isLegacyDummyName(p.pianoB)) { p.pianoB = null; modified = true; }
      if (isLegacyDummyName(p.strings)) { p.strings = null; modified = true; }
      if (isLegacyDummyName(p.stringsB)) { p.stringsB = null; modified = true; }
      if (isLegacyDummyName(p.synth)) { p.synth = null; modified = true; }
      return p;
    });
    if (modified) {
      localStorage.setItem(PROG_KEY, JSON.stringify(cleaned));
    }
    return cleaned;
  } catch { return Array(8).fill(null); }
})();

function snapshot() {
  const activeTab = document.querySelector(".syn-tab-btn.on")?.dataset.synTab || "synth";
  return cloneData({
    on: { ...state.on },
    oct: { ...state.oct },
    transpose: state.transpose,
    focus: { ...state.focus },
    synTab: activeTab,
    knobs: Object.fromEntries([...knobs].map(([k, c]) => [k, c.get()])),
    drawbars: drawbars.get(),
    drawbarsB: drawbarsB.get(),
    sel: Object.fromEntries(Object.entries(selectors).map(([k, s]) => [k, s.get()])),
    layers: layers.state(),
    piano: state.pianoName ?? null,
    pianoB: state.pianoNameB ?? null,
    strings: state.stringsName ?? null,
    stringsB: state.stringsNameB ?? null,
    synth: state.synthName ?? null,
    synthPreset: typeof synthPreset === "number" ? synthPreset : 0,
    workstation: ws?.getState?.() ?? null,
    routing: audioMidi?.getRouting?.() ?? { ...DEFAULT_ROUTING },
  });
}

const DEFAULT_PANEL = snapshot();

function recall(rawProgram) {
  if (!rawProgram) return;
  const p = cloneData(rawProgram);
  isRecalling = true;
  try {
    if (state.sustain) setSustain(false);

    // 1. Restaura todos os knobs e faders (com fallback limpo ao padrão)
    const defaultKnobs = DEFAULT_PANEL.knobs || {};
    for (const [k, ctrl] of knobs) {
      const val = p.knobs && typeof p.knobs[k] === "number" ? p.knobs[k] : defaultKnobs[k];
      if (typeof val === "number") ctrl.set(val);
    }

    // 2. Restaura drawbars das duas layers
    drawbars.set(Array.isArray(p.drawbars) ? p.drawbars : DEFAULT_PANEL.drawbars);
    drawbarsB.set(Array.isArray(p.drawbarsB) ? p.drawbarsB : DEFAULT_PANEL.drawbarsB);

    // 3. Restaura todos os seletores (com fallback ao padrão)
    const defaultSel = DEFAULT_PANEL.sel || {};
    for (const [k, selCtrl] of Object.entries(selectors)) {
      const val = p.sel && p.sel[k] !== undefined ? p.sel[k] : defaultSel[k];
      if (val !== undefined && val !== null) selCtrl.set(val);
    }

    // 4. Restaura estado exclusivo das layers (A/B, nível, oitava, zona, split)
    const layerData = p.layers || DEFAULT_PANEL.layers;
    layers.restore(layerData);
    for (const s of SECTIONS) {
      for (const L of LAYERS) {
        const l = layers.get(s, L);
        setLayerOct(s, L, l.octave);
        setZone(s, L, l.zone);
        const lvl = layerData?.[s]?.[L]?.level;
        if (typeof lvl === "number") knobs.get(`L.${s}.${L}.level`)?.set(lvl);
      }
    }

    // 5. Restaura foco de layer, aba Synth/Strings, módulos ativos, oitavas e transpose
    for (const s of SECTIONS) {
      state.focus[s] = p.focus?.[s] ?? DEFAULT_PANEL.focus[s] ?? "A";
    }
    if (p.synTab) setSynTab(p.synTab);

    for (const s of SECTIONS) {
      const active = p.on && typeof p.on[s] === "boolean" ? p.on[s] : Boolean(DEFAULT_PANEL.on[s]);
      setOn(s, active);
    }
    for (const s of SECTIONS) {
      const octVal = p.oct && typeof p.oct[s] === "number" ? p.oct[s] : (DEFAULT_PANEL.oct[s] ?? 0);
      setOct(s, octVal);
    }
    setTranspose(typeof p.transpose === "number" ? p.transpose : (DEFAULT_PANEL.transpose ?? 0));

    // 6. Restaura timbres exclusivos de Piano (A/B), Strings (A/B) e Synth (preservando estado on/off e osc)
    const resolveSoundIndex = (list, name, renderFn) => {
      if (!name) return -1;
      let idx = list.findIndex((s) => s.name === name);
      if (idx < 0) {
        list.push({ name, size: 0 });
        idx = list.length - 1;
        saveSoundListsState();
        renderFn();
      }
      return idx;
    };

    const pIdxA = resolveSoundIndex(pianoSounds.A, p.piano, renderPianoList);
    selectPiano(pIdxA, "A", { preserveState: true });

    const pIdxB = resolveSoundIndex(pianoSounds.B, p.pianoB, renderPianoList);
    selectPiano(pIdxB, "B", { preserveState: true });

    const sIdxA = resolveSoundIndex(stringsSounds, p.strings, renderStringsList);
    selectStrings(sIdxA, "A", { preserveState: true });

    const sIdxB = resolveSoundIndex(stringsSounds, p.stringsB, renderStringsList);
    selectStrings(sIdxB, "B", { preserveState: true });

    const synIdx = resolveSoundIndex(synthSounds, p.synth, renderSynthList);
    selectSynthSound(synIdx, { preserveState: true, presetIndex: typeof p.synthPreset === "number" ? p.synthPreset : 0 });

    // 7. Restaura estado do layout Workstation / Pads
    if (p.workstation && ws?.setState) {
      ws.setState(p.workstation);
    }

    // 8. Restaura roteamento independente de saída por instrumento do Program
    audioMidi?.setRouting?.(p.routing || DEFAULT_ROUTING, { fromProgram: true, programIndex: state.program });

    renderPianoList();
    renderStringsList();
    renderSynthList();
    refreshLayers();
    refreshFxLeds();
  } finally {
    isRecalling = false;
  }
}
let storeArmed = false;
function armStore(armed) {
  storeArmed = armed;
  const btn = $("storeBtn");
  if (btn) {
    btn.classList.toggle("on", storeArmed);
    btn.setAttribute("aria-pressed", storeArmed);
  }
  if (storeArmed) {
    oled("STORE ATIVADO", "Selecione o slot (1-8)", "Clique para gravar o preset");
  } else {
    oled(null, null, layerSummary());
  }
}
$("storeBtn")?.addEventListener("click", () => {
  if (!access.full) { lockedNotice(access, "Store"); return; }
  armStore(!storeArmed);
});

async function blobToBase64(blob) {
  return new Promise((resolve, reject) => {
    const reader = new FileReader();
    reader.onloadend = () => resolve(reader.result);
    reader.onerror = reject;
    reader.readAsDataURL(blob);
  });
}

function base64ToBlob(dataUrl) {
  const parts = dataUrl.split(',');
  const mimeMatch = parts[0].match(/:(.*?);/);
  const mime = mimeMatch ? mimeMatch[1] : 'application/octet-stream';
  const bstr = atob(parts[1]);
  let n = bstr.length;
  const u8arr = new Uint8Array(n);
  while (n--) {
    u8arr[n] = bstr.charCodeAt(n);
  }
  return new Blob([u8arr], { type: mime });
}

$("exportProgBtn")?.addEventListener("click", async () => {
  if (!access.full) { lockedNotice(access, "Export"); return; }
  try {
    oled("EXPORTANDO BANCO", "Coletando timbres e presets...", layerSummary());
    saveSoundListsState();

    const allSounds = [...pianoSounds.A, ...pianoSounds.B, ...stringsSounds, ...synthSounds];
    const embeddedSounds = [];

    for (const s of allSounds) {
      if (!s || !s.name) continue;
      let blob = s.file instanceof Blob ? s.file : (s.converted?.file instanceof Blob ? s.converted.file : null);
      if (!blob && s.nativePath && nativeBridge.active && (s.size || 0) <= 25 * 1024 * 1024) {
        try {
          const buf = await readSourceBytes(s);
          blob = new Blob([buf], { type: "application/octet-stream" });
        } catch {}
      }
      if (blob && blob.size <= 25 * 1024 * 1024) {
        try {
          const b64 = await blobToBase64(blob);
          embeddedSounds.push({
            name: s.name,
            size: blob.size,
            dataBase64: b64,
          });
        } catch (e) {
          console.warn("Falha ao codificar som para exportação:", s.name, e);
        }
      }
    }

    const data = {
      version: "2.0",
      type: "LabPiano_Preset_Bank",
      exportedAt: new Date().toISOString(),
      programs: programs.map((p) => p ?? null),
      soundLists: {
        piano: {
          A: pianoSounds.A.map(serializeSoundItem),
          B: pianoSounds.B.map(serializeSoundItem),
        },
        strings: stringsSounds.map(serializeSoundItem),
        synth: synthSounds.map(serializeSoundItem),
      },
      embeddedSounds,
    };

    const jsonStr = JSON.stringify(data);
    const jsonBlob = new Blob([jsonStr], { type: "application/json" });
    const url = URL.createObjectURL(jsonBlob);
    const a = document.createElement("a");
    a.href = url;
    a.download = `labpiano-presets-${new Date().toISOString().slice(0, 10)}.json`;
    document.body.appendChild(a);
    a.click();
    document.body.removeChild(a);
    URL.revokeObjectURL(url);
    oled("BANCO EXPORTADO", `${programs.filter(Boolean).length} presets · ${embeddedSounds.length} timbres embutidos`, layerSummary());
  } catch (err) {
    console.error(err);
    oled("Erro ao exportar", String(err.message || err), layerSummary());
  }
});

$("importProgBtn")?.addEventListener("click", () => {
  if (!access.full) { lockedNotice(access, "Import"); return; }
  $("importProgFile")?.click();
});

$("importProgFile")?.addEventListener("change", async (e) => {
  const file = e.target.files?.[0];
  if (!file) return;
  try {
    oled("IMPORTANDO BANCO", "Lendo presets e timbres...", layerSummary());
    const text = await file.text();
    const data = JSON.parse(text);
    const importedProgs = Array.isArray(data) ? data : data.programs;
    if (!Array.isArray(importedProgs)) throw new Error("Formato de arquivo inválido");

    const embeddedPathMap = new Map();
    if (data.embeddedSounds && Array.isArray(data.embeddedSounds) && nativeBridge.active) {
      for (const emb of data.embeddedSounds) {
        if (emb.name && emb.dataBase64) {
          try {
            const b64Payload = emb.dataBase64.includes(",") ? emb.dataBase64.split(",")[1] : emb.dataBase64;
            const res = await nativeBridge.request("cacheConvertedSf2", {
              name: emb.name,
              key: `imp_${emb.name.replace(/\.[^.]+$/, "")}`,
              base64: b64Payload,
            });
            if (res?.path) embeddedPathMap.set(emb.name, res.path);
          } catch (err) {
            console.warn("Erro ao restaurar timbre embutido:", emb.name, err);
          }
        }
      }
    }

    // 2. Restaura listas de timbres das seções
    if (data.soundLists) {
      const attachImported = (item) => {
        if (embeddedPathMap.has(item.name)) item.nativePath = embeddedPathMap.get(item.name);
        return attachNativeSlice(item);
      };
      if (Array.isArray(data.soundLists.piano)) {
        for (const item of data.soundLists.piano) {
          if (item.name && !pianoSounds.A.some((s) => s.name === item.name)) pianoSounds.A.push(attachImported(item));
        }
      } else if (data.soundLists.piano && typeof data.soundLists.piano === "object") {
        if (Array.isArray(data.soundLists.piano.A)) {
          for (const item of data.soundLists.piano.A) {
            if (item.name && !pianoSounds.A.some((s) => s.name === item.name)) pianoSounds.A.push(attachImported(item));
          }
        }
        if (Array.isArray(data.soundLists.piano.B)) {
          for (const item of data.soundLists.piano.B) {
            if (item.name && !pianoSounds.B.some((s) => s.name === item.name)) pianoSounds.B.push(attachImported(item));
          }
        }
      }
      if (Array.isArray(data.soundLists.strings)) {
        for (const item of data.soundLists.strings) {
          if (item.name && !stringsSounds.some((s) => s.name === item.name)) stringsSounds.push(attachImported(item));
        }
      }
      if (Array.isArray(data.soundLists.synth)) {
        for (const item of data.soundLists.synth) {
          if (item.name && !synthSounds.some((s) => s.name === item.name)) synthSounds.push(attachImported(item));
        }
      }
      saveSoundListsState();
    }

    // 3. Restaura os 8 presets do banco
    for (let i = 0; i < 8; i++) {
      programs[i] = importedProgs[i] ?? null;
    }
    localStorage.setItem(PROG_KEY, JSON.stringify(programs));

    document.querySelectorAll("#programs .btn.prog").forEach((b, i) => {
      b.classList.toggle("saved", !!programs[i]);
    });

    renderPianoList();
    renderStringsList();
    renderSynthList();

    const activeIndex = programs[state.program] ? state.program : programs.findIndex(Boolean);
    if (activeIndex >= 0 && programs[activeIndex]) {
      state.program = activeIndex;
      recall(programs[activeIndex]);
      showProgram();
    }

    oled("BANCO IMPORTADO", `${programs.filter(Boolean).length} presets restaurados`, layerSummary());
  } catch (err) {
    console.error(err);
    oled("Erro ao importar", String(err.message || err), layerSummary());
  } finally {
    e.target.value = "";
  }
});

function saveProgramSlot(i, b) {
  programs[i] = snapshot();
  try {
    localStorage.setItem(PROG_KEY, JSON.stringify(programs));
    localStorage.setItem("labpiano.last_program", String(i));
  } catch { /* sem storage */ }
  b?.classList.add("saved");
  oled(`Program ${i + 1} gravado!`, "Configuração salva no slot", layerSummary());
  armStore(false);
  showProgram();
}

const progEl = $("programs");
for (let i = 0; i < 8; i++) {
  const b = document.createElement("button");
  b.className = "btn prog";
  b.innerHTML = `<span class="led"></span><b>${i + 1}</b><i class="slot"></i>`;
  b.title = "Clique: chamar · Segurar (1s) ou Store: gravar";
  b.classList.toggle("saved", !!programs[i]);

  let holdTimer = null;
  let didHold = false;
  b.addEventListener("pointerdown", (e) => {
    if (e.button !== 0) return;
    didHold = false;
    holdTimer = setTimeout(() => {
      didHold = true;
      state.program = i;
      saveProgramSlot(i, b);
    }, 1100);
  });
  const clearHold = () => {
    if (holdTimer) { clearTimeout(holdTimer); holdTimer = null; }
  };
  b.addEventListener("pointerup", clearHold);
  b.addEventListener("pointerleave", clearHold);
  b.addEventListener("pointercancel", clearHold);

  b.addEventListener("click", (e) => {
    if (!access.full) { lockedNotice(access, "Programs"); return; }
    if (didHold) {
      didHold = false;
      return;
    }
    state.program = i;
    try { localStorage.setItem("labpiano.last_program", String(i)); } catch { /* sem storage */ }
    if (e.shiftKey || storeArmed) {
      saveProgramSlot(i, b);
    } else if (programs[i]) {
      recall(programs[i]);
      oled(`Program ${i + 1}`, null, layerSummary());
    } else {
      oled(`Program ${i + 1}`, "Slot vazio", "Segure para gravar");
    }
    showProgram();
  });
  progEl.appendChild(b);
}
showProgram();

// ---------- Medidor (eventos vindos direto do CoreAudio tap) ----------
const meterLeds = [...document.querySelectorAll("#meter i")];
let lastLit = -1;
function updateMeterPeak(peak) {
  const dbv = 20 * Math.log10(peak || 1e-6);
  const lit = Math.max(0, Math.min(meterLeds.length, Math.round((dbv + 48) / (48 / meterLeds.length))));
  if (lit !== lastLit) {
    lastLit = lit;
    for (let i = 0; i < meterLeds.length; i++) {
      meterLeds[i].classList.toggle("lit", i < lit);
    }
  }
}
const cpuMeterEl = $("cpuMeter");
const cpuValEl = $("cpuVal");
let lastCpuPct = -1;
let lastCpuLevel = "";
function updateCpuMeter(percent) {
  const p = Math.max(0, Math.min(100, Math.round(Number(percent) || 0)));
  const level = p <= 50 ? "ok" : (p <= 79 ? "warn" : "crit");
  if (cpuValEl && p !== lastCpuPct) {
    lastCpuPct = p;
    cpuValEl.textContent = `${p}%`;
  }
  if (cpuMeterEl && level !== lastCpuLevel) {
    lastCpuLevel = level;
    cpuMeterEl.dataset.level = level;
  }
}
updateCpuMeter(0);

if (nativeBridge.active) {
  nativeBridge.onEvent("meter", (ev) => {
    if (!document.hidden && ev && typeof ev.peak === "number") updateMeterPeak(ev.peak);
  });
  nativeBridge.onEvent("cpuLoad", (ev) => {
    if (!document.hidden && ev && typeof ev.percent === "number") updateCpuMeter(ev.percent);
  });
}

SECTIONS.forEach((s) => setOn(s, state.on[s]));
refreshFxLeds();
mountTabs(document.querySelector(".panel"));
mountKeyNav(document.querySelector(".keybed"));
addEventListener("resize", refreshSplit);
if (!access.full) {
  const css = document.createElement("link");
  css.rel = "stylesheet";
  css.href = "css/lock.css";
  document.head.appendChild(css);
  for (const sel of [".m-organ", ".m-synth", ".m-fx"]) lockBlock(document.querySelector(sel), access);
}
// Com ?sf2= (modo embutido) o piano pedido já fica selecionado e api/sounds nem é consultada:
// um 404 sempre aparece no console do navegador, mesmo tratado no JS.
// Chamada final para inicializar o app
setup();

// Palco do nativo: 1600 × 840 escalado para caber na janela (largura e altura), como o setTransform do JUCE.
// Em telas pequenas fica o layout em faixas/abas (mobile.js).
function fitStage() {
  const on = innerWidth >= 1000 && innerHeight >= 520;
  document.body.classList.toggle("stage", on);
  const h = parseFloat(getComputedStyle(document.documentElement).getPropertyValue("--stage-h")) || 840; // o Workstation é mais alto
  if (on) document.documentElement.style.setProperty("--stage-zoom", Math.max(0.6, Math.min((innerWidth - 24) / 1600, (innerHeight - 20) / h)).toFixed(4));
  refreshSplit();
}
addEventListener("resize", fitStage);
fitStage();

// Tela cheia (o resize que ela dispara reajusta o palco). iPhone não tem a API: botão some.
const fsBtn = $("fsBtn");
if (fsBtn && !document.fullscreenEnabled) fsBtn.hidden = true;
fsBtn?.addEventListener("click", () => {
  if (document.fullscreenElement) document.exitFullscreen();
  else document.documentElement.requestFullscreen().catch(() => {});
});
if (fsBtn) document.addEventListener("fullscreenchange", () => {
  const on = !!document.fullscreenElement;
  fsBtn.classList.toggle("on", on);
  fsBtn.setAttribute("aria-label", on ? "Sair da tela cheia" : "Tela cheia");
  fsBtn.title = on ? "Sair da tela cheia (Esc)" : "Tela cheia";
  fsBtn.querySelector(".ic").innerHTML = icon(on ? "fullscreenExit" : "fullscreen", { size: 13 });
  fitStage();
});
// Layout do painel: Stage (padrão) ou Workstation (css/fantom.css). O <head> aplica o salvo antes de pintar.
const SKINS = [["nord", "Stage", "#8c1a11"], ["fantom", "Workstation", "#111214"]];
function setSkin(id) {
  const [key, label, color] = SKINS.find((s) => s[0] === id) ?? SKINS[0];
  ws?.reset();
  if (key === "nord") delete document.documentElement.dataset.skin;
  else document.documentElement.dataset.skin = key;
  $("skinName").textContent = label;
  $("skinBtn").classList.toggle("on", key !== "nord");
  document.querySelector('meta[name="theme-color"]')?.setAttribute("content", color);
  try { localStorage.setItem("labpiano.skin", key); } catch { /* sem storage */ }
  nativeBridge.send("routing", { directMidi: !state.splitArmed && key !== "fantom" });
  fitStage();
}
setSkin(document.documentElement.dataset.skin ?? "nord");
$("skinBtn").addEventListener("click", () => {
  const i = SKINS.findIndex((s) => s[0] === (document.documentElement.dataset.skin ?? "nord"));
  setSkin(SKINS[(i + 1) % SKINS.length][0]);
});

// Cor do layout Workstation (seleção e persistência via localStorage "labpiano.ws_color")
const WS_COLORS = ["red", "orange", "yellow", "green", "moss", "darkblue", "lightblue", "purple", "white", "gray", "camo", "colorful", "rabisco", "fogo", "nuvem"];
function setWsColor(color) {
  const validColor = WS_COLORS.includes(color) ? color : "red";
  document.documentElement.dataset.wsColor = validColor;
  try { localStorage.setItem("labpiano.ws_color", validColor); } catch { /* sem storage */ }
  const menu = $("wsColorMenu");
  if (menu) {
    menu.querySelectorAll("button[data-ws-color]").forEach((btn) => {
      const isSel = btn.dataset.wsColor === validColor;
      btn.classList.toggle("on", isSel);
      btn.setAttribute("aria-checked", isSel ? "true" : "false");
    });
  }
}

const savedWsColor = (() => {
  try { return localStorage.getItem("labpiano.ws_color"); } catch { return "red"; }
})() || "red";
setWsColor(savedWsColor);

const wsColorMenu = $("wsColorMenu");
if (wsColorMenu) {
  wsColorMenu.addEventListener("click", (e) => {
    const btn = e.target.closest("button[data-ws-color]");
    if (btn) {
      setWsColor(btn.dataset.wsColor);
    }
  });
}

async function resolvePadTimbreSource(source) {
  const name = source.name || "Timbre";
  const cleanName = name.replace(/\.(sf2|npno|nsmp|nsmp3|nsmp4|svz|wav|mp3|aif|aiff|flac|m4a|caf)$/i, "");
  const isSf2Family = /\.(sf2|npno|nsmp|nsmp3|nsmp4|svz)$/i.test(name) || (/\.wav$/i.test(name) && (source.size || 0) <= 8 * 1024 * 1024);

  if (isSf2Family) {
    const entry = attachNativeSlice({
      ...source,
      nord: source.nord ?? isNord(name),
      fantom: source.fantom ?? isFantom(name),
      wav: source.wav ?? isWav(name),
    });
    const resolved = await getSf2Source(entry);
    if (nativeBridge.active) {
      let base64 = null;
      if (!resolved.nativePath && resolved.file) {
        base64 = arrayBufferToBase64(await resolved.file.arrayBuffer());
      }
      const res = await nativeBridge.request("loadPadTimbre", {
        kind: "sf2",
        name: cleanName,
        path: resolved.nativePath ?? null,
        base64,
      });
      return { kind: "sf2", name: cleanName, path: res?.path || resolved.nativePath || null };
    }
    return { kind: "sf2", name: cleanName, path: null };
  }

  // Áudio direto (.mp3, .aif, .m4a, .flac, .caf ou .wav > 8MB)
  if (nativeBridge.active) {
    let base64 = null;
    if (!source.nativePath && source.file) {
      base64 = arrayBufferToBase64(await source.file.arrayBuffer());
    }
    const res = await nativeBridge.request("loadPadTimbre", {
      kind: "audio",
      name: cleanName,
      path: source.nativePath ?? null,
      base64,
    });
    return { kind: "audio", name: cleanName, path: res?.path || source.nativePath || null };
  }
  return { kind: "audio", name: cleanName, path: null };
}

function listLoadedPadTimbres() {
  const out = [];
  const seen = new Set();
  const pushList = (arr, sectionLabel) => {
    for (const s of arr) {
      if (!s || s.none || !hasPlayableSource(s)) continue;
      const key = `${s.name}:${s.nativePath || s.size || 0}`;
      if (seen.has(key)) continue;
      seen.add(key);
      out.push({ name: s.name, sectionLabel, entry: s });
    }
  };
  pushList(stringsSounds, "Strings");
  pushList(synthSounds, "Synth");
  pushList(pianoSounds.A, "Piano A");
  pushList(pianoSounds.B, "Piano B");
  return out;
}

// Pads, arpejador, chord memory, tempo e sequenciador (só agem no layout Workstation).
ws = mountWorkstation({
  noteOn,
  noteOff,
  allNotesOff,
  noteName,
  oled,
  resolvePadTimbre: resolvePadTimbreSource,
  listLoadedTimbres: listLoadedPadTimbres,
});

// Registra os botões do módulo de Pads (incluindo Pads Contínuos, Timbre, +1, Assign/Play e os 16 pads) no MIDI Learn.
midiLearn.registerTarget($("padContBtn"), "pad:cont", "Contínuos", () => $("padContBtn")?.click(), true);
midiLearn.registerTarget($("padTimbreBtn"), "pad:timbre", "Timbre dos Pads", () => $("padTimbreBtn")?.click(), true);
midiLearn.registerTarget($("padOctBtn"), "pad:oct", "Oitava +1", () => $("padOctBtn")?.click(), true);
midiLearn.registerTarget($("padAssign"), "pad:assign", "Assign / Play", () => $("padAssign")?.click(), true);
for (const btn of document.querySelectorAll("#padMode button[data-pmode]")) {
  const pm = btn.dataset.pmode;
  midiLearn.registerTarget(btn, `pad:mode:${pm}`, `Modo ${btn.textContent.trim()}`, () => btn.click(), true);
}
ws.getPadElements?.().forEach((pad, i) => {
  const toneSuffix = i < CONT_KEYS.length ? ` (${CONT_KEYS[i]})` : "";
  midiLearn.registerTarget(pad, `pad:btn:${i}`, `Pad ${i + 1}${toneSuffix}`, () => ws.triggerPad(i), true);
});

