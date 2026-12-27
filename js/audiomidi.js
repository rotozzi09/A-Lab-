// Gerenciamento completo de Áudio e MIDI nativo macOS (CoreAudio HAL + CoreMIDI + CoreAudioKit)
// com 4 abas: Audio Device, MIDI Devices, MIDI Learn e Audio Routing por Program.
import { nativeBridge } from "./native-bridge.js";
import { formatMidiSource } from "./midilearn.js";

const STORAGE_KEY = "labpiano.audiosetup";

export const DEFAULT_ROUTING = {
  organ: "main",
  rotary: "main",
  pianoA: "main",
  pianoB: "main",
  synthA: "main",
  synthB: "main",
  synthC: "main",
};

const ROUTING_SECTIONS = [
  { key: "organ", label: "Organ", desc: "Órgão (Drawbars A/B direto)" },
  { key: "rotary", label: "Rotary", desc: "Simulação de caixa giratória / Leslie" },
  { key: "pianoA", label: "Piano A", desc: "Layer A do módulo Piano" },
  { key: "pianoB", label: "Piano B", desc: "Layer B do módulo Piano" },
  { key: "synthA", label: "Synth A", desc: "Sintetizador / Sample Layer A" },
  { key: "synthB", label: "Synth B", desc: "Sintetizador Layer B" },
  { key: "synthC", label: "Synth C", desc: "Seção Strings / Synth C (Layers A+B)" },
];

const BUFFER_DESCRIPTIONS = {
  32: { tag: "Extremo", desc: "Latência ultrabaixa para interfaces Thunderbolt/USB de alto desempenho." },
  64: { tag: "Ultra Rápido", desc: "Resposta imediata nas teclas para performance ao vivo exigente." },
  128: { tag: "Recomendado", desc: "Equilíbrio ideal entre latência mínima e estabilidade." },
  256: { tag: "Equilibrado", desc: "Padrão seguro para múltiplas camadas sem sobrecarga." },
  512: { tag: "Alta Estabilidade", desc: "Indicado para maior folga de processamento." },
  1024: { tag: "Máxima Segurança", desc: "Tolerância elevada para evitar cortes em projetos pesados." },
  2048: { tag: "Estúdio Pesado", desc: "Buffer estendido para máxima proteção contra dropouts." },
};

const PERF_PRESETS = [
  { mode: "live", label: "Palco / MacBook", tag: "Recomendado (Leve)", desc: "Polifonia otimizada para tocar ao vivo com máxima estabilidade térmica." },
  { mode: "studio", label: "Estúdio (Fidelidade)", tag: "Mais CPU", desc: "Polifonia expandida e processamento completo para estúdio." },
];

const escHtml = (s) => String(s ?? "")
  .replace(/&/g, "&amp;")
  .replace(/</g, "&lt;")
  .replace(/>/g, "&gt;")
  .replace(/"/g, "&quot;");

export function mountAudioMidi({
  button,
  dialog,
  midiLearn,
  keyOn,
  keyOff,
  onNativeNoteVisual,
  onNativeSustainVisual,
  onNativeModVisual,
  onNativeBendVisual,
  setSustain,
  setMod,
  setBend,
  onProgramChange,
  allNotesOff,
  notify,
  onPerfModeChange,
}) {
  const defaults = {
    driverMode: "coreaudio",
    audioOutputId: "default",
    audioInputId: "default",
    activeOutputChannels: null,
    activeInputChannels: null,
    sampleRate: null,
    bufferSamples: 512,
    midiInputId: "all",
    enabledMidiInputIds: null,
    midiChannel: "all",
    midiOutputId: "none",
    midiThru: false,
    perfMode: "live",
    routing: { ...DEFAULT_ROUTING },
  };

  let state = { ...defaults, routing: { ...DEFAULT_ROUTING } };
  try {
    const saved = JSON.parse(localStorage.getItem(STORAGE_KEY) || "{}");
    state = {
      ...defaults,
      ...saved,
      routing: { ...DEFAULT_ROUTING, ...(saved.routing || {}) },
    };
    if (!state.driverMode) state.driverMode = "coreaudio";
    if (!state.audioOutputId) state.audioOutputId = "default";
    if (!state.audioInputId) state.audioInputId = "default";
    if (!state.midiInputId) state.midiInputId = "all";
    if (Array.isArray(state.enabledMidiInputIds) && state.enabledMidiInputIds.length === 0) {
      state.enabledMidiInputIds = null;
    }
    if (!state.midiChannel) state.midiChannel = "all";
    if (!state.midiOutputId) state.midiOutputId = "none";
  } catch {
    state = { ...defaults, routing: { ...DEFAULT_ROUTING } };
  }

  const persist = () => {
    try {
      localStorage.setItem(STORAGE_KEY, JSON.stringify(state));
    } catch {
      // sem storage
    }
  };

  let activeTab = "audio";
  let currentProgramNum = 1;
  let activityTimer = null;
  let forgetConfirmTimer = null;
  let forgetArmed = false;

  let nativeAudioState = {
    driverMode: state.driverMode,
    sampleRate: Number(state.sampleRate) || 44100,
    bufferSamples: Number(state.bufferSamples) || 512,
    latencyMs: ((Number(state.bufferSamples) || 512) / (Number(state.sampleRate) || 44100)) * 1000,
    running: nativeBridge.active,
    activeDeviceName: nativeBridge.active ? "Saída Padrão do macOS" : "Modo Web (Sem Hardware)",
    activeInputDeviceName: "Entrada Padrão",
    selectedOutputId: state.audioOutputId,
    selectedInputId: state.audioInputId,
    savedOutputMissing: false,
    savedInputMissing: false,
    outputChannels: 2,
    outputChannelList: [{ index: 0, label: "Output 1" }, { index: 1, label: "Output 2" }],
    inputChannelList: [],
    activeOutputChannels: [0, 1],
    activeInputChannels: [],
    supportedSampleRates: nativeBridge.active ? [44100, 48000] : [],
    supportedBufferSizes: nativeBridge.active ? [64, 128, 256, 512, 1024] : [],
    sampleRateSettable: true,
    bufferSettable: true,
    exclusiveLockApp: "",
    configApp: "",
    deviceAlive: true,
    transport: "CoreAudio",
    audioWarning: "",
    error: "",
    midiError: "",
    routing: { ...state.routing },
    routingFallbacks: {},
    audioDevices: [],
    audioInputDevices: [],
    midiInputs: [],
    midiOutputs: [],
    bluetoothMidiDevices: [],
  };

  const btnLed = button.querySelector(".led");
  const $id = (id) => dialog.querySelector(`#${id}`);

  const els = {
    closeBtn: $id("amCloseBtn"),
    doneBtn: $id("amDoneBtn"),
    connLed: $id("amConnLed"),
    connText: $id("amConnText"),
    sumDevice: $id("amSumDevice"),
    sumChannels: $id("amSumChannels"),
    sumClock: $id("amSumClock"),
    sumMidi: $id("amSumMidi"),
    alertBox: $id("amAudioAlert"),
    alertText: $id("amAudioAlertText"),
    alertReopenBtn: $id("amAlertReopenBtn"),
    tabs: [...dialog.querySelectorAll(".am-tab[data-am-tab]")],
    panels: [...dialog.querySelectorAll(".am-tab-panel[data-am-panel]")],

    // Tab 1: Audio Device
    driverSelect: $id("amDriverSelect"),
    audioInSelect: $id("amAudioIn"),
    audioOutSelect: $id("amAudioOut"),
    testAudioBtn: $id("amTestAudioBtn"),
    controlPanelBtn: $id("amControlPanelBtn"),
    resetDeviceBtn: $id("amResetDeviceBtn"),
    resumeAudioBtn: $id("amResumeAudioBtn"),
    outChannelsBox: $id("amOutChannelsBox"),
    inChannelsBox: $id("amInChannelsBox"),
    srSelect: $id("amSrSelect"),
    srHint: $id("amSrHint"),
    bufferSelect: $id("amBufferSelect"),
    bufHint: $id("amBufHint"),
    deviceMeta: $id("amDeviceMeta"),
    audioStatusMsg: $id("amAudioStatusMsg"),
    bufferGrid: $id("amBufferGrid"),
    srVal: $id("amSrVal"),
    latVal: $id("amLatVal"),
    bufferVal: $id("amBufferVal"),
    engineStateVal: $id("amEngineStateVal"),
    copyDiagBtn: $id("amCopyDiagBtn"),
    perfGrid: $id("amPerfGrid"),

    // Tab 2: MIDI Devices
    midiInputsBox: $id("amMidiInputsBox"),
    rescanMidiBtn: $id("amRescanMidiBtn"),
    midiInSelect: $id("amMidiIn"),
    midiChannelSelect: $id("amMidiChannel"),
    midiOutSelect: $id("amMidiOut"),
    testMidiOutBtn: $id("amTestMidiOutBtn"),
    midiThruCheck: $id("amMidiThru"),
    panicBtn: $id("amPanicBtn"),
    bluetoothMidiBtn: $id("amBluetoothMidiBtn"),
    bleList: $id("amBleList"),
    midiLed: $id("amMidiActLed"),
    midiMonitorMsg: $id("amMidiMonitorMsg"),

    // Tab 3: MIDI Learn
    learnModeToggle: $id("amLearnModeToggle"),
    learnBtn: $id("amLearnBtn"),
    learnFinishBtn: $id("amLearnFinishBtn"),
    forgetAllBtn: $id("amForgetAllBtn"),
    learnCountBadge: $id("amLearnCountBadge"),
    learnArmedBanner: $id("amLearnArmedBanner"),
    learnStatusLed: $id("amLearnStatusLed"),
    learnBannerText: $id("amLearnBannerText"),
    learnTargetSelect: $id("amLearnTargetSelect"),
    learnTargetBtn: $id("amLearnTargetBtn"),
    learnLastEvent: $id("amLearnLastEvent"),
    learnTableBody: $id("amLearnTableBody"),

    // Tab 4: Audio Routing
    routingProgLabel: $id("amRoutingProgLabel"),
    routingList: $id("amRoutingList"),
    routingStatus: $id("amRoutingStatus"),
    routingResetBtn: $id("amRoutingResetBtn"),
  };

  function switchTab(tabId) {
    activeTab = tabId || "audio";
    for (const btn of els.tabs) {
      const active = btn.dataset.amTab === activeTab;
      btn.classList.toggle("active", active);
      btn.setAttribute("aria-selected", active ? "true" : "false");
    }
    for (const panel of els.panels) {
      const active = panel.dataset.amPanel === activeTab;
      panel.classList.toggle("active", active);
      panel.hidden = !active;
    }
  }

  for (const btn of els.tabs) {
    btn.addEventListener("click", () => switchTab(btn.dataset.amTab));
  }

  function flashMidi(msg) {
    if (!button.classList.contains("midi-activity")) button.classList.add("midi-activity");
    if (dialog.open) {
      if (els.midiLed && !els.midiLed.classList.contains("active")) els.midiLed.classList.add("active");
      if (els.midiMonitorMsg && msg) els.midiMonitorMsg.textContent = msg;
    }
    clearTimeout(activityTimer);
    activityTimer = setTimeout(() => {
      button.classList.remove("midi-activity");
      if (els.midiLed) els.midiLed.classList.remove("active");
    }, 140);
  }

  function processMidiBytes(ev, handledNatively = false) {
    const st = Number(ev.status) || 0;
    const a = Number(ev.data1) || 0;
    const b = Number(ev.data2) || 0;
    const ch = Number(ev.channel) || ((st & 0x0f) + 1);
    const cmd = st & 0xf0;

    if (dialog.open) {
      let monitorText = "";
      if (cmd === 0x90 && b > 0) monitorText = `Nota On: #${a} · Vel: ${b} · Canal ${ch}`;
      else if (cmd === 0x80 || (cmd === 0x90 && b === 0)) monitorText = `Nota Off: #${a} · Canal ${ch}`;
      else if (cmd === 0xb0) monitorText = `CC ${a}: ${b} · Canal ${ch}`;
      else if (cmd === 0xe0) monitorText = `Pitch Bend: ${((((b << 7) | a) - 8192) / 8192 * 100).toFixed(0)}% · Canal ${ch}`;
      else if (cmd === 0xc0) monitorText = `Program Change: #${a} · Canal ${ch}`;
      else if (cmd === 0xa0 || cmd === 0xd0) monitorText = `Aftertouch: ${cmd === 0xa0 ? `#${a} (${b})` : a} · Canal ${ch}`;
      flashMidi(monitorText);
    } else {
      flashMidi("");
    }

    if (midiLearn?.handleEvent?.({ status: st, data1: a, data2: b, channel: ch, type: ev.type })) {
      return;
    }

    if (handledNatively) {
      if (cmd === 0x90 && b > 0) onNativeNoteVisual?.(a, b);
      else if (cmd === 0x80 || (cmd === 0x90 && b === 0)) onNativeNoteVisual?.(a, 0);
      else if (cmd === 0xb0 && a === 64) onNativeSustainVisual?.(b >= 64);
      else if (cmd === 0xb0 && a === 1) onNativeModVisual?.(b / 127);
      else if (cmd === 0xe0) onNativeBendVisual?.((((b << 7) | a) - 8192) / 8192);
      else if (cmd === 0xc0) onProgramChange?.(a % 8);
      return;
    }

    if (cmd === 0x90 && b > 0) keyOn(a, b);
    else if (cmd === 0x80 || (cmd === 0x90 && b === 0)) keyOff(a);
    else if (cmd === 0xb0 && a === 64) setSustain(b >= 64);
    else if (cmd === 0xb0 && a === 1) setMod(b / 127);
    else if (cmd === 0xe0) setBend((((b << 7) | a) - 8192) / 8192);
    else if (cmd === 0xc0) onProgramChange?.(a % 8);
  }

  function syncNativeMidiConfig() {
    nativeBridge.send("setMidiConfig", {
      inputId: state.midiInputId,
      enabledInputIds: Array.isArray(state.enabledMidiInputIds) ? state.enabledMidiInputIds : null,
      channel: state.midiChannel,
      outputId: state.midiOutputId,
      thru: Boolean(state.midiThru),
      learnActive: Boolean(midiLearn?.getMode?.()),
      learnArmed: Boolean(midiLearn?.getArmed?.()),
    });
  }

  function updateSummaryAndAlerts() {
    const sr = Math.round(nativeAudioState.sampleRate || 44100);
    const buf = Number(nativeAudioState.bufferSamples) || Number(state.bufferSamples) || 512;
    const lat = Number.isFinite(nativeAudioState.latencyMs) ? nativeAudioState.latencyMs : (buf / sr) * 1000;
    const activeOut = nativeAudioState.activeOutputChannels || [0, 1];
    const midiInputsCount = (nativeAudioState.midiInputs || []).length;
    const learnCount = (midiLearn?.getAssignments?.() || []).length;

    if (els.sumDevice) els.sumDevice.textContent = nativeAudioState.activeDeviceName || "Saída Padrão";
    if (els.sumChannels) {
      els.sumChannels.textContent = activeOut.length ? activeOut.map((c) => c + 1).join(",") : "Nenhum";
    }
    if (els.sumClock) {
      els.sumClock.textContent = `${(sr / 1000).toFixed(1)} kHz · ${buf} smpl (~${lat.toFixed(1)} ms)`;
    }
    if (els.sumMidi) {
      els.sumMidi.textContent = `${midiInputsCount} entrada(s) · ${learnCount} mapa(s)`;
    }

    if (els.connLed && els.connText) {
      if (!nativeBridge.active) {
        els.connLed.className = "am-led-dot warn";
        els.connText.textContent = "Navegador (Sem Hardware)";
      } else if (!nativeAudioState.running || nativeAudioState.error) {
        els.connLed.className = "am-led-dot err";
        els.connText.textContent = "Desconectado / Parado";
      } else if (nativeAudioState.savedOutputMissing || nativeAudioState.exclusiveLockApp || nativeAudioState.audioWarning) {
        els.connLed.className = "am-led-dot warn";
        els.connText.textContent = "Atenção";
      } else {
        els.connLed.className = "am-led-dot ok";
        els.connText.textContent = "Conectado";
      }
    }

    // Banner de alerta claro para dispositivo ausente, uso exclusivo, erro de inicialização ou rejeição de clock/buffer
    if (els.alertBox && els.alertText) {
      let msg = "";
      let isError = false;
      if (nativeAudioState.error) {
        msg = `Falha na inicialização do dispositivo de áudio: ${nativeAudioState.error}`;
        isError = true;
      } else if (nativeAudioState.exclusiveLockApp) {
        msg = `Dispositivo em uso exclusivo por "${nativeAudioState.exclusiveLockApp}". Feche o outro aplicativo ou clique em Reabrir / Reset Device.`;
        isError = true;
      } else if (nativeAudioState.savedOutputMissing) {
        msg = `A interface de áudio salva anteriormente não está conectada. Usando saída padrão temporariamente — selecione outro dispositivo ou reconecte a interface.`;
      } else if (nativeAudioState.savedInputMissing) {
        msg = `O dispositivo de entrada de áudio salvo anteriormente está indisponível. Selecione outro dispositivo de entrada.`;
      } else if (nativeAudioState.audioWarning) {
        msg = nativeAudioState.audioWarning;
      }
      els.alertBox.hidden = !msg;
      els.alertBox.classList.toggle("error", isError);
      els.alertText.textContent = msg;
    }
  }

  function renderChannelsBoxes() {
    if (els.outChannelsBox) {
      const list = nativeAudioState.outputChannelList || [];
      const activeSet = new Set(nativeAudioState.activeOutputChannels || list.map((c) => c.index));
      if (!list.length) {
        els.outChannelsBox.innerHTML = `<label class="am-check-label"><input type="checkbox" disabled /> <span>Nenhum canal de saída</span></label>`;
      } else {
        els.outChannelsBox.innerHTML = list.map((ch) => {
          const checked = activeSet.has(ch.index) ? "checked" : "";
          return `<label class="am-check-label"><input type="checkbox" data-out-ch="${ch.index}" ${checked} /> <span>${escHtml(ch.label || `Output ${ch.index + 1}`)}</span></label>`;
        }).join("");
      }
    }

    if (els.inChannelsBox) {
      const list = nativeAudioState.inputChannelList || [];
      const activeSet = new Set(nativeAudioState.activeInputChannels || list.map((c) => c.index));
      if (!list.length || state.audioInputId === "none") {
        els.inChannelsBox.innerHTML = `<label class="am-check-label"><input type="checkbox" disabled /> <span>Sem canais de entrada ativos</span></label>`;
      } else {
        els.inChannelsBox.innerHTML = list.map((ch) => {
          const checked = activeSet.has(ch.index) ? "checked" : "";
          return `<label class="am-check-label"><input type="checkbox" data-in-ch="${ch.index}" ${checked} /> <span>${escHtml(ch.label || `Input ${ch.index + 1}`)}</span></label>`;
        }).join("");
      }
    }
  }

  function updateAudioDeviceList() {
    const isWin = nativeAudioState.platform === "windows";
    if (els.driverSelect) {
      if (isWin) {
        const asioList = nativeAudioState.asioDrivers || [];
        let dHtml = `<option value="wasapi">Windows WASAPI (Baixa Latência)</option>`;
        for (const a of asioList) {
          dHtml += `<option value="${escHtml(String(a.id))}">${escHtml(a.name)}</option>`;
        }
        els.driverSelect.innerHTML = dHtml;
        els.driverSelect.value = state.driverMode && state.driverMode.startsWith("asio:") ? state.driverMode : "wasapi";
      } else {
        els.driverSelect.value = state.driverMode === "coreaudio-direct" ? "coreaudio-direct" : "coreaudio";
      }
    }

    if (els.audioOutSelect) {
      const devs = nativeAudioState.audioDevices || [];
      let html = isWin
        ? `<option value="default">Saída Padrão do Windows (WASAPI)</option>`
        : `<option value="default">Saída Padrão do macOS (CoreAudio)</option>`;
      let foundSaved = state.audioOutputId === "default";
      for (const d of devs) {
        const idStr = String(d.id);
        const sel = idStr === String(state.audioOutputId);
        if (sel) foundSaved = true;
        html += `<option value="${escHtml(idStr)}" ${sel ? "selected" : ""}>${escHtml(d.name)}${d.channels ? ` (${d.channels} ch)` : ""}</option>`;
      }
      if (!foundSaved && state.audioOutputId && state.audioOutputId !== "default") {
        html += `<option value="${escHtml(state.audioOutputId)}" selected>⚠ Indisponível (Salvo): ${escHtml(state.audioOutputId)}</option>`;
      }
      els.audioOutSelect.innerHTML = html;
    }

    if (els.audioInSelect) {
      const inDevs = nativeAudioState.audioInputDevices || [];
      let html = `<option value="default" ${state.audioInputId === "default" ? "selected" : ""}>Entrada Padrão do macOS</option>`;
      html += `<option value="none" ${state.audioInputId === "none" ? "selected" : ""}>Nenhuma (Desativada)</option>`;
      let foundIn = state.audioInputId === "default" || state.audioInputId === "none";
      for (const d of inDevs) {
        const idStr = String(d.id);
        const sel = idStr === String(state.audioInputId);
        if (sel) foundIn = true;
        html += `<option value="${escHtml(idStr)}" ${sel ? "selected" : ""}>${escHtml(d.name)}${d.channels ? ` (${d.channels} ch)` : ""}</option>`;
      }
      if (!foundIn && state.audioInputId) {
        html += `<option value="${escHtml(state.audioInputId)}" selected>⚠ Indisponível (Salvo): ${escHtml(state.audioInputId)}</option>`;
      }
      els.audioInSelect.innerHTML = html;
    }

    if (els.deviceMeta) {
      const transport = nativeAudioState.transport || "CoreAudio";
      const chCount = nativeAudioState.outputChannels || 2;
      els.deviceMeta.textContent = `${transport} · ${chCount} ch`;
    }

    renderChannelsBoxes();

    if (els.audioStatusMsg) {
      if (!nativeBridge.active) {
        els.audioStatusMsg.textContent = "Interface web sem ponte nativa macOS — abra o app macOS (WorkestraPiano) para acesso real a CoreAudio/CoreMIDI.";
      } else if (nativeAudioState.running === false) {
        els.audioStatusMsg.textContent = nativeAudioState.error
          ? `Erro CoreAudio: ${nativeAudioState.error}`
          : "CoreAudio parado — clique em Reabrir, Reset Device ou selecione outra saída.";
      } else {
        const midiCount = (nativeAudioState.midiInputs || []).length;
        els.audioStatusMsg.textContent = `CoreAudio ativo (${nativeAudioState.activeDeviceName || "Padrão"} · ${Math.round(nativeAudioState.sampleRate || 44100)} Hz) · ${midiCount} controlador(es) MIDI conectado(s).`;
      }
    }
    updateSummaryAndAlerts();
  }

  function updateAudioMetrics() {
    const sr = Math.round(nativeAudioState.sampleRate || 44100);
    const bufSamples = Number(nativeAudioState.bufferSamples) || Number(state.bufferSamples) || 256;
    const bufLat = (bufSamples / sr) * 1000;
    const totalLat = Number.isFinite(nativeAudioState.latencyMs) ? nativeAudioState.latencyMs : bufLat;

    if (els.srVal) els.srVal.textContent = `${sr.toLocaleString()} Hz`;
    if (els.latVal) els.latVal.textContent = `~${totalLat.toFixed(1)} ms`;
    if (els.bufferVal) els.bufferVal.textContent = `${bufSamples} amostras (~${bufLat.toFixed(1)} ms)`;

    // Apenas Sample Rates realmente suportados pelo dispositivo selecionado
    if (els.srSelect) {
      const rawRates = Array.isArray(nativeAudioState.supportedSampleRates) && nativeAudioState.supportedSampleRates.length
        ? nativeAudioState.supportedSampleRates.map(Number).filter((x) => Number.isFinite(x) && x > 0)
        : (nativeBridge.active ? [sr] : []);
      const uniqueRates = [...new Set(rawRates)].sort((a, b) => a - b);
      if (uniqueRates.length === 0) {
        els.srSelect.innerHTML = `<option value="${sr}">${sr.toLocaleString()} Hz (somente leitura web)</option>`;
        els.srSelect.disabled = true;
      } else {
        if (!uniqueRates.includes(sr)) uniqueRates.push(sr);
        uniqueRates.sort((a, b) => a - b);
        els.srSelect.innerHTML = uniqueRates
          .map((r) => `<option value="${r}" ${r === sr ? "selected" : ""}>${r.toLocaleString()} Hz</option>`)
          .join("");
        els.srSelect.disabled = nativeAudioState.sampleRateSettable === false;
      }
      if (els.srHint) {
        els.srHint.textContent = nativeAudioState.sampleRateSettable === false
          ? "Sample rate bloqueado pelo driver/dispositivo atual."
          : `Frequências suportadas pelo dispositivo (${uniqueRates.length}).`;
      }
    }

    // Apenas Buffer Sizes realmente suportados pelo dispositivo
    const rawBuffers = Array.isArray(nativeAudioState.supportedBufferSizes) && nativeAudioState.supportedBufferSizes.length
      ? nativeAudioState.supportedBufferSizes.map(Number).filter((x) => Number.isFinite(x) && x >= 16)
      : (nativeBridge.active ? [64, 128, 256, 512, 1024] : [bufSamples]);
    const supportedBufs = [...new Set(rawBuffers.includes(bufSamples) ? rawBuffers : [...rawBuffers, bufSamples])].sort((a, b) => a - b);

    if (els.bufferSelect) {
      els.bufferSelect.innerHTML = supportedBufs
        .map((s) => `<option value="${s}" ${s === bufSamples ? "selected" : ""}>${s} samples (~${((s / sr) * 1000).toFixed(1)} ms)</option>`)
        .join("");
      els.bufferSelect.disabled = !nativeBridge.active || nativeAudioState.bufferSettable === false;
    }
    if (els.bufHint) {
      els.bufHint.textContent = nativeAudioState.bufferSettable === false
        ? "Tamanho de buffer fixo pelo driver/dispositivo atual."
        : `Tamanhos suportados pelo dispositivo (${supportedBufs[0]}–${supportedBufs[supportedBufs.length - 1]} samples).`;
    }

    if (els.engineStateVal) {
      if (nativeBridge.active) {
        if (nativeAudioState.running) {
          els.engineStateVal.textContent = state.driverMode === "coreaudio-direct"
            ? "CoreAudio Direct Ativo"
            : "CoreAudio + DSP Ativo";
          els.engineStateVal.className = "diag-val engine-state ok";
        } else {
          els.engineStateVal.textContent = nativeAudioState.error
            ? `Parado (${nativeAudioState.error})`
            : "CoreAudio Parado";
          els.engineStateVal.className = "diag-val engine-state warn";
        }
      } else {
        els.engineStateVal.textContent = "Somente app macOS (CoreAudio)";
        els.engineStateVal.className = "diag-val engine-state warn";
      }
    }

    if (els.bufferGrid) {
      els.bufferGrid.innerHTML = supportedBufs.map((s) => {
        const isSel = s === bufSamples;
        const estLat = ((s / sr) * 1000).toFixed(1);
        const meta = BUFFER_DESCRIPTIONS[s] || { tag: `${s} smpl`, desc: "Tamanho de buffer suportado pelo dispositivo." };
        return `
          <button type="button" class="buffer-card ${isSel ? "active" : ""}" data-samples="${s}">
            <div class="buf-head">
              <span class="buf-samples">${s} amostras</span>
              <span class="buf-lat">~${estLat} ms</span>
            </div>
            <div class="buf-tag">${meta.tag}</div>
            <p class="buf-desc">${meta.desc}</p>
          </button>
        `;
      }).join("");
    }

    if (els.perfGrid) {
      const curMode = state.perfMode === "studio" ? "studio" : "live";
      els.perfGrid.innerHTML = PERF_PRESETS.map((p) => {
        const isSel = p.mode === curMode;
        return `
          <button type="button" class="buffer-card ${isSel ? "active" : ""}" data-perf="${p.mode}">
            <div class="buf-head">
              <span class="buf-samples">${p.label}</span>
              <span class="buf-lat">${isSel ? "Ativo" : ""}</span>
            </div>
            <div class="buf-tag">${p.tag}</div>
            <p class="buf-desc">${p.desc}</p>
          </button>
        `;
      }).join("");
    }

    updateSummaryAndAlerts();
    renderRoutingTab();
  }

  function updateMidiDeviceList() {
    const inputs = nativeAudioState.midiInputs || [];
    const outputs = nativeAudioState.midiOutputs || [];
    const bleDevices = nativeAudioState.bluetoothMidiDevices || [];

    const hasConnectedIn = inputs.length > 0;
    button.classList.toggle("has-midi", hasConnectedIn);
    if (btnLed) {
      btnLed.title = hasConnectedIn
        ? `${inputs.length} controlador(es) CoreMIDI conectado(s)`
        : "Nenhum controlador CoreMIDI detectado";
    }

    if (els.midiInSelect) {
      const currentIn = String(state.midiInputId);
      let inHtml = `<option value="all">Todos os Dispositivos (Omni)</option>`;
      for (const input of inputs) {
        const idStr = String(input.id);
        const sel = idStr === currentIn ? "selected" : "";
        inHtml += `<option value="${escHtml(idStr)}" ${sel}>${escHtml(input.name || "CoreMIDI Input")}</option>`;
      }
      els.midiInSelect.innerHTML = inHtml;
    }

    if (els.midiInputsBox) {
      if (!inputs.length) {
        const msg = nativeAudioState.midiError
          ? `Erro CoreMIDI: ${escHtml(nativeAudioState.midiError)}`
          : "Nenhum controlador MIDI conectado no momento";
        els.midiInputsBox.innerHTML = `<label class="am-check-label"><input type="checkbox" disabled /> <span>${msg}</span></label>`;
      } else {
        const enabledSet = Array.isArray(state.enabledMidiInputIds)
          ? new Set(state.enabledMidiInputIds.map(String))
          : null;
        els.midiInputsBox.innerHTML = inputs.map((input) => {
          const idStr = String(input.id);
          const isChecked = enabledSet
            ? enabledSet.has(idStr)
            : (state.midiInputId === "all" || String(state.midiInputId) === idStr);
          return `<label class="am-check-label"><input type="checkbox" data-midi-id="${escHtml(idStr)}" ${isChecked ? "checked" : ""} /> <span>${escHtml(input.name || "Controlador MIDI")}</span></label>`;
        }).join("");
      }
    }

    if (els.midiOutSelect) {
      const currentOut = String(state.midiOutputId);
      let outHtml = `<option value="none">Desativada (Nenhuma)</option>`;
      let outFound = currentOut === "none";
      for (const output of outputs) {
        const idStr = String(output.id);
        const sel = idStr === currentOut;
        if (sel) outFound = true;
        outHtml += `<option value="${escHtml(idStr)}" ${sel ? "selected" : ""}>${escHtml(output.name || "CoreMIDI Output")}</option>`;
      }
      if (!outFound && currentOut && currentOut !== "none") {
        outHtml += `<option value="${escHtml(currentOut)}" selected>⚠ Saída indisponível (Salva)</option>`;
      }
      els.midiOutSelect.innerHTML = outHtml;
    }

    if (els.bleList) {
      if (!bleDevices.length) {
        els.bleList.innerHTML = `<div class="am-ble-empty">Nenhum dispositivo Bluetooth MIDI pareado detectado. Use “Buscar / Parear Bluetooth MIDI” para localizar dispositivos BLE próximos.</div>`;
      } else {
        els.bleList.innerHTML = bleDevices.map((d) => `
          <div class="am-ble-item">
            <span class="am-ble-name"><i class="am-led-dot ${d.connected ? "ok" : "warn"}"></i>${escHtml(d.name)}</span>
            <span class="am-ble-state ${d.connected ? "ok" : ""}">${d.connected ? "Conectado" : "Offline / Pareado"}</span>
          </div>
        `).join("");
      }
    }

    updateSummaryAndAlerts();
  }

  // ---------- Aba 3: MIDI Learn ----------

  function populateLearnTargetPicker() {
    if (!els.learnTargetSelect || !midiLearn?.listTargets) return;
    const list = midiLearn.listTargets();
    const curVal = els.learnTargetSelect.value;
    const grouped = new Map();
    for (const item of list) {
      const cat = item.category || "Geral";
      if (!grouped.has(cat)) grouped.set(cat, []);
      grouped.get(cat).push(item);
    }
    let html = "";
    for (const [cat, items] of grouped) {
      html += `<optgroup label="${escHtml(cat)}">` +
        items.map((t) => `<option value="${escHtml(t.id)}">${escHtml(t.name)}</option>`).join("") +
        `</optgroup>`;
    }
    els.learnTargetSelect.innerHTML = html;
    if (curVal && list.some((t) => t.id === curVal)) els.learnTargetSelect.value = curVal;
  }

  function renderLearnTab(snap) {
    if (!snap) return;
    const list = snap.assignments || [];
    if (els.learnCountBadge) els.learnCountBadge.textContent = `${list.length} mapeado(s)`;
    if (els.learnModeToggle) {
      els.learnModeToggle.classList.toggle("on", Boolean(snap.mode));
      els.learnModeToggle.textContent = snap.mode ? "MIDI Learn Ativo" : "Iniciar MIDI Learn";
    }
    if (els.learnFinishBtn) {
      els.learnFinishBtn.hidden = !snap.mode && !snap.armed;
    }
    if (els.learnArmedBanner) {
      els.learnArmedBanner.classList.toggle("armed", Boolean(snap.armed));
    }
    if (els.learnStatusLed) {
      els.learnStatusLed.className = `am-led-dot ${snap.armed ? "armed" : (snap.mode ? "ok" : "")}`;
    }
    if (els.learnBannerText) {
      if (snap.armed) {
        els.learnBannerText.textContent = `Aguardando movimento MIDI para "${snap.armedName}" — mexa um knob, slider, botão ou tecla física agora.`;
      } else if (snap.mode) {
        els.learnBannerText.textContent = "Modo MIDI Learn ativo: selecione um controle abaixo ou clique diretamente no painel.";
      } else {
        els.learnBannerText.textContent = "Clique em “Iniciar MIDI Learn” ou escolha um parâmetro abaixo para mapear ao controlador.";
      }
    }
    if (els.learnLastEvent) {
      if (snap.lastEvent) {
        const le = snap.lastEvent;
        els.learnLastEvent.textContent = `${le.label} · Canal ${le.channel} · Valor ${le.value}`;
      } else {
        els.learnLastEvent.textContent = "Nenhum evento recebido";
      }
    }

    if (els.learnTableBody) {
      if (!list.length) {
        els.learnTableBody.innerHTML = `<tr><td colspan="6" class="am-empty-cell">Nenhuma associação MIDI configurada.</td></tr>`;
      } else {
        els.learnTableBody.innerHTML = list.map((a) => `
          <tr data-assign-id="${escHtml(a.id)}">
            <td><strong>${escHtml(a.targetName)}</strong></td>
            <td>
              <select class="am-inline-sel" data-edit-field="msgType" aria-label="Tipo de mensagem MIDI">
                <option value="cc" ${a.msgType === "cc" ? "selected" : ""}>CC</option>
                <option value="note" ${a.msgType === "note" ? "selected" : ""}>Note</option>
                <option value="pc" ${a.msgType === "pc" ? "selected" : ""}>PC</option>
                <option value="pb" ${a.msgType === "pb" ? "selected" : ""}>Pitch Bend</option>
                <option value="at" ${a.msgType === "at" ? "selected" : ""}>Aftertouch</option>
              </select>
            </td>
            <td>
              <input type="number" class="am-inline-num" min="0" max="127" data-edit-field="number" value="${a.number}" ${a.msgType === "pb" ? "disabled" : ""} aria-label="Número MIDI" />
            </td>
            <td>
              <select class="am-inline-sel" data-edit-field="channel" aria-label="Canal MIDI">
                <option value="all" ${a.channel === "all" ? "selected" : ""}>Omni</option>
                ${Array.from({ length: 16 }, (_, idx) => {
                  const ch = idx + 1;
                  return `<option value="${ch}" ${Number(a.channel) === ch ? "selected" : ""}>Ch ${ch}</option>`;
                }).join("")}
              </select>
            </td>
            <td><code>${a.lastValue != null ? a.lastValue : "—"}</code></td>
            <td>
              <div class="am-table-actions">
                <button type="button" class="btn small am-mini-btn" data-learn-rearm="${escHtml(a.targetId)}" title="Reaprender com controlador físico">Reaprender</button>
                <button type="button" class="btn small am-mini-btn am-danger-btn" data-learn-remove="${escHtml(a.id)}" title="Remover associação">Remover</button>
              </div>
            </td>
          </tr>
        `).join("");
      }
    }
    updateSummaryAndAlerts();
    syncNativeMidiConfig();
  }

  // ---------- Aba 4: Audio Routing ----------

  function availableRouteOptions() {
    const hwCh = Math.max(1, Number(nativeAudioState.outputChannels) || 2);
    const activeList = Array.isArray(nativeAudioState.activeOutputChannels) && nativeAudioState.activeOutputChannels.length
      ? nativeAudioState.activeOutputChannels
      : Array.from({ length: hwCh }, (_, i) => i);
    const activeSet = new Set(activeList);

    const options = [{ value: "main", label: hwCh === 1 ? "Main Mono (Out 1)" : "Main Estéreo (Out 1 + 2)" }];
    for (let i = 0; i < hwCh; i += 2) {
      if (i + 1 < hwCh) {
        if (activeSet.has(i) || activeSet.has(i + 1)) {
          options.push({ value: `pair:${i}`, label: `Estéreo Out ${i + 1} + ${i + 2}` });
        }
      }
    }
    for (let c = 0; c < hwCh; c++) {
      if (activeSet.has(c)) {
        options.push({ value: `mono:${c}`, label: `Mono Out ${c + 1}` });
      }
    }
    options.push({ value: "off", label: "Desativada (Mute)" });
    return options;
  }

  function renderRoutingTab() {
    if (!els.routingList) return;
    if (els.routingProgLabel) els.routingProgLabel.textContent = `Program ${currentProgramNum}`;

    const opts = availableRouteOptions();
    const fallbacks = nativeAudioState.routingFallbacks || {};
    let hasFallback = false;

    els.routingList.innerHTML = ROUTING_SECTIONS.map((sec) => {
      const currentVal = state.routing?.[sec.key] || "main";
      const inOpts = opts.some((o) => o.value === currentVal);
      const isFallback = Boolean(fallbacks[sec.key]) || (!inOpts && currentVal !== "main" && currentVal !== "off");
      if (isFallback) hasFallback = true;

      let selectHtml = opts.map((o) => `<option value="${escHtml(o.value)}" ${o.value === currentVal ? "selected" : ""}>${escHtml(o.label)}</option>`).join("");
      if (!inOpts) {
        selectHtml += `<option value="${escHtml(currentVal)}" selected>${escHtml(currentVal)} (Fallback → Main 1+2)</option>`;
      }

      const badgeClass = currentVal === "off" ? "am-badge off" : (isFallback ? "am-badge warn" : "am-badge");
      const badgeLabel = currentVal === "off"
        ? "Mudo"
        : (isFallback ? "Fallback 1+2" : (currentVal === "main" ? "Main 1+2" : currentVal.toUpperCase()));

      return `
        <div class="am-routing-row">
          <div class="am-routing-name">
            <strong>${escHtml(sec.label)}</strong>
            <span>${escHtml(sec.desc)}</span>
          </div>
          <select class="am-select" data-route-sec="${escHtml(sec.key)}" aria-label="Saída de áudio para ${escHtml(sec.label)}">
            ${selectHtml}
          </select>
          <span class="${badgeClass}">${escHtml(badgeLabel)}</span>
        </div>
      `;
    }).join("");

    if (els.routingStatus) {
      els.routingStatus.textContent = hasFallback
        ? "Aviso: algumas saídas configuradas neste Program excedem os canais da interface atual e estão tocando no Main (1+2)."
        : `Interface atual disponibiliza ${nativeAudioState.outputChannels || 2} canal(is) de saída.`;
    }
  }

  // ---------- Native Bridge Actions ----------

  async function applyAudioDriver(driver) {
    const isWin = nativeAudioState.platform === "windows";
    if (isWin) {
      state.driverMode = (typeof driver === "string" && (driver === "wasapi" || driver.startsWith("asio:")))
        ? driver
        : "wasapi";
    } else {
      state.driverMode = driver === "coreaudio-direct" ? "coreaudio-direct" : "coreaudio";
    }
    persist();
    if (!nativeBridge.active) { updateAudioDeviceList(); updateAudioMetrics(); return; }
    try {
      const next = await nativeBridge.request("setAudioDriver", { driver: state.driverMode });
      if (next) nativeAudioState = { ...nativeAudioState, ...next };
      updateAudioDeviceList();
      updateAudioMetrics();
      const label = isWin
        ? (state.driverMode.startsWith("asio:") ? `ASIO (${state.driverMode.slice(5)})` : "WASAPI Exclusive/Shared")
        : (state.driverMode === "coreaudio-direct" ? "CoreAudio Direct" : "CoreAudio Studio");
      notify?.(null, null, `Driver: ${label}`);
    } catch (err) {
      notify?.(isWin ? "Erro de Áudio" : "Erro CoreAudio", String(err.message || err), null);
    }
  }

  async function applyAudioOutput(deviceId) {
    state.audioOutputId = deviceId || "default";
    persist();
    if (!nativeBridge.active) { updateAudioDeviceList(); return; }
    try {
      const next = await nativeBridge.request("setAudioDevice", { deviceId: state.audioOutputId });
      if (next) nativeAudioState = { ...nativeAudioState, ...next };
      updateAudioDeviceList();
      updateAudioMetrics();
      notify?.(null, null, "Saída CoreAudio atualizada");
    } catch (err) {
      nativeAudioState.error = err.message || "Falha ao alternar dispositivo de saída.";
      updateAudioDeviceList();
    }
  }

  async function applyAudioInput(deviceId) {
    state.audioInputId = deviceId || "default";
    persist();
    if (!nativeBridge.active) { updateAudioDeviceList(); return; }
    try {
      const next = await nativeBridge.request("setAudioInputDevice", { deviceId: state.audioInputId });
      if (next) nativeAudioState = { ...nativeAudioState, ...next };
      updateAudioDeviceList();
      updateSummaryAndAlerts();
    } catch (err) {
      notify?.("Erro Entrada de Áudio", String(err.message || err), null);
    }
  }

  async function applyAudioChannels(outIndices, inIndices) {
    if (outIndices !== undefined) state.activeOutputChannels = outIndices;
    if (inIndices !== undefined) state.activeInputChannels = inIndices;
    persist();
    if (!nativeBridge.active) {
      if (Array.isArray(outIndices)) nativeAudioState.activeOutputChannels = outIndices;
      if (Array.isArray(inIndices)) nativeAudioState.activeInputChannels = inIndices;
      renderChannelsBoxes();
      renderRoutingTab();
      updateSummaryAndAlerts();
      return;
    }
    try {
      const payload = {};
      if (outIndices !== undefined) payload.outputChannels = outIndices;
      if (inIndices !== undefined) payload.inputChannels = inIndices;
      const next = await nativeBridge.request("setAudioChannels", payload);
      if (next) nativeAudioState = { ...nativeAudioState, ...next };
      renderChannelsBoxes();
      renderRoutingTab();
      updateSummaryAndAlerts();
    } catch (err) {
      notify?.("Erro Canais", String(err.message || err), null);
    }
  }

  async function applySampleRate(sr) {
    if (!sr) return;
    state.sampleRate = sr;
    persist();
    if (!nativeBridge.active) return;
    try {
      const next = await nativeBridge.request("setSampleRate", { sampleRate: sr });
      if (next) nativeAudioState = { ...nativeAudioState, ...next };
      updateAudioDeviceList();
      updateAudioMetrics();
      notify?.(null, `Sample Rate: ${Math.round(nativeAudioState.sampleRate || sr)} Hz`, nativeAudioState.audioWarning || "CoreAudio atualizado");
    } catch (err) {
      notify?.("Erro CoreAudio", String(err.message || err), null);
    }
  }

  async function applyBufferSamples(samples) {
    if (!samples) return;
    state.bufferSamples = samples;
    persist();
    if (!nativeBridge.active) { updateAudioMetrics(); return; }
    try {
      const info = await nativeBridge.request("setBufferSamples", { samples });
      if (info) nativeAudioState = { ...nativeAudioState, ...info };
      updateAudioDeviceList();
      updateAudioMetrics();
      notify?.(null, `CoreAudio: ${nativeAudioState.bufferSamples || samples} amostras`, nativeAudioState.audioWarning || "Aplicado no hardware");
    } catch (err) {
      notify?.("Erro CoreAudio", String(err.message || err), null);
    }
  }

  async function applyRouting(nextMap, { fromProgram = false, programIndex = null } = {}) {
    if (programIndex != null) currentProgramNum = Number(programIndex) + 1;
    const normalized = { ...DEFAULT_ROUTING };
    for (const sec of ROUTING_SECTIONS) {
      const val = nextMap?.[sec.key];
      normalized[sec.key] = typeof val === "string" && val.length ? val : "main";
    }
    state.routing = normalized;
    if (!fromProgram) persist();
    renderRoutingTab();
    if (!nativeBridge.active) return;
    try {
      const info = await nativeBridge.request("setAudioRouting", { routing: normalized });
      if (info) nativeAudioState = { ...nativeAudioState, ...info };
      renderRoutingTab();
    } catch (err) {
      console.warn("Erro ao aplicar roteamento de áudio:", err);
    }
  }

  async function refreshNativeAudioMidiState() {
    if (!nativeBridge.active) {
      updateMidiDeviceList();
      updateAudioDeviceList();
      updateAudioMetrics();
      return;
    }
    try {
      const info = await nativeBridge.request("getAudioMidiState", {});
      if (info) {
        nativeAudioState = { ...nativeAudioState, ...info };
        updateMidiDeviceList();
        updateAudioDeviceList();
        updateAudioMetrics();
      }
    } catch (err) {
      console.warn("Erro ao consultar estado CoreAudio/CoreMIDI:", err);
    }
  }

  if (nativeBridge.active) {
    (async () => {
      syncNativeMidiConfig();
      if (state.driverMode && state.driverMode !== "coreaudio") {
        await nativeBridge.request("setAudioDriver", { driver: state.driverMode }).catch(() => {});
      }
      if (state.audioOutputId && state.audioOutputId !== "default") {
        await nativeBridge.request("setAudioDevice", { deviceId: state.audioOutputId }).catch(() => {});
      }
      if (state.audioInputId && state.audioInputId !== "default") {
        await nativeBridge.request("setAudioInputDevice", { deviceId: state.audioInputId }).catch(() => {});
      }
      if (state.sampleRate) {
        await nativeBridge.request("setSampleRate", { sampleRate: Number(state.sampleRate) }).catch(() => {});
      }
      const desiredBuf = Number(state.bufferSamples) || 256;
      await nativeBridge.request("setBufferSamples", { samples: desiredBuf }).catch(() => {});
      if (Array.isArray(state.activeOutputChannels) || Array.isArray(state.activeInputChannels)) {
        await nativeBridge.request("setAudioChannels", {
          outputChannels: state.activeOutputChannels,
          inputChannels: state.activeInputChannels,
        }).catch(() => {});
      }
      await nativeBridge.request("setAudioRouting", { routing: state.routing }).catch(() => {});
      await refreshNativeAudioMidiState();
    })();

    nativeBridge.onEvent("midiEvent", (ev) => {
      if (!ev) return;
      processMidiBytes(ev, Boolean(ev.handledNatively));
    });
    nativeBridge.onEvent("midiDevices", (ev) => {
      if (!ev) return;
      nativeAudioState.midiInputs = ev.inputs || [];
      nativeAudioState.midiOutputs = ev.outputs || [];
      if (Array.isArray(ev.bluetoothMidiDevices)) nativeAudioState.bluetoothMidiDevices = ev.bluetoothMidiDevices;
      if ("midiError" in ev) nativeAudioState.midiError = ev.midiError || "";
      if ("midiClientReady" in ev) nativeAudioState.midiClientReady = ev.midiClientReady;
      if ("midiInputPortReady" in ev) nativeAudioState.midiInputPortReady = ev.midiInputPortReady;
      if ("midiSourcesCount" in ev) nativeAudioState.midiSourcesCount = ev.midiSourcesCount;
      if ("midiConnectedCount" in ev) nativeAudioState.midiConnectedCount = ev.midiConnectedCount;
      if ("midiPacketsReceived" in ev) nativeAudioState.midiPacketsReceived = ev.midiPacketsReceived;
      if ("midiProtocol" in ev) nativeAudioState.midiProtocol = ev.midiProtocol;
      updateMidiDeviceList();
      updateAudioDeviceList();
      if (ev.notice) notify?.(null, null, ev.notice);
    });
    nativeBridge.onEvent("audioState", (ev) => {
      if (!ev) return;
      nativeAudioState = { ...nativeAudioState, ...ev };
      updateMidiDeviceList();
      updateAudioDeviceList();
      updateAudioMetrics();
      if (ev.running === false) {
        notify?.("Aviso CoreAudio", ev.error || "Abra Audio/MIDI → Reabrir", null);
      }
    });
  } else {
    button.classList.remove("has-midi");
    if (typeof navigator !== "undefined" && navigator.requestMIDIAccess) {
      navigator.requestMIDIAccess().then((midiAccess) => {
        const handleWebMidiInputs = () => {
          const inputs = [];
          for (const input of midiAccess.inputs.values()) {
            inputs.push({ id: input.id, name: input.name || "Web MIDI Input", manufacturer: input.manufacturer || "" });
            input.onmidimessage = (ev) => {
              const [status, data1, data2 = 0] = ev.data;
              processMidiBytes({ status, data1, data2, channel: (status & 0x0f) + 1 }, false);
            };
          }
          nativeAudioState.midiInputs = inputs;
          updateMidiDeviceList();
        };
        midiAccess.onstatechange = handleWebMidiInputs;
        handleWebMidiInputs();
      }).catch((err) => {
        console.warn("Web MIDI access not available:", err);
      });
    }
  }

  // ---------- Event Listeners ----------

  button.addEventListener("click", () => {
    populateLearnTargetPicker();
    refreshNativeAudioMidiState();
    if (els.midiChannelSelect) els.midiChannelSelect.value = state.midiChannel;
    if (els.midiThruCheck) els.midiThruCheck.checked = Boolean(state.midiThru);
    if (midiLearn?.getAssignments) {
      renderLearnTab({
        mode: midiLearn.getMode?.(),
        armed: midiLearn.getArmed?.(),
        armedName: null,
        lastEvent: midiLearn.getLastEvent?.(),
        assignments: midiLearn.getAssignments(),
      });
    }
    dialog.showModal();
  });

  els.closeBtn?.addEventListener("click", () => dialog.close());
  els.doneBtn?.addEventListener("click", () => dialog.close());
  dialog.addEventListener("click", (e) => { if (e.target === dialog) dialog.close(); });

  els.driverSelect?.addEventListener("change", (e) => applyAudioDriver(e.target.value));
  els.audioOutSelect?.addEventListener("change", (e) => applyAudioOutput(e.target.value));
  els.audioInSelect?.addEventListener("change", (e) => applyAudioInput(e.target.value));
  els.srSelect?.addEventListener("change", (e) => applySampleRate(Number(e.target.value)));
  els.bufferSelect?.addEventListener("change", (e) => applyBufferSamples(Number(e.target.value)));

  els.outChannelsBox?.addEventListener("change", () => {
    const boxes = [...els.outChannelsBox.querySelectorAll('input[type="checkbox"][data-out-ch]')];
    const indices = boxes.filter((b) => b.checked).map((b) => Number(b.dataset.outCh));
    applyAudioChannels(indices, undefined);
  });

  els.inChannelsBox?.addEventListener("change", () => {
    const boxes = [...els.inChannelsBox.querySelectorAll('input[type="checkbox"][data-in-ch]')];
    const indices = boxes.filter((b) => b.checked).map((b) => Number(b.dataset.inCh));
    applyAudioChannels(undefined, indices);
  });

  els.testAudioBtn?.addEventListener("click", () => {
    if (!nativeBridge.active) {
      if (els.audioStatusMsg) els.audioStatusMsg.textContent = "Sem áudio no navegador — abra o app macOS nativo.";
      notify?.("Sem áudio no navegador", "Áudio nativo só no app Mac", null);
      return;
    }
    nativeBridge.send("testChime", {});
    notify?.(null, "Som de teste CoreAudio enviado", null);
  });

  els.controlPanelBtn?.addEventListener("click", async () => {
    if (!nativeBridge.active) {
      notify?.("Painel da Interface", "Disponível somente no aplicativo nativo macOS.", null);
      return;
    }
    try {
      const res = await nativeBridge.request("openDeviceControlPanel", { bundleId: nativeAudioState.configApp || "" });
      notify?.(
        "Painel do Dispositivo",
        res?.vendorPanel ? "Painel da interface de áudio aberto." : "Abrindo Configuração de Áudio e MIDI do macOS.",
        null
      );
    } catch {
      notify?.("Painel do Dispositivo", "Abra Configuração de Áudio e MIDI nos Utilitários do macOS.", null);
    }
  });

  const handleReopenAudio = async () => {
    if (!nativeBridge.active) {
      notify?.("Sem áudio no navegador", "Abra o aplicativo nativo no macOS", null);
      return;
    }
    try {
      const info = await nativeBridge.request("restartAudioEngine", {});
      if (info) nativeAudioState = { ...nativeAudioState, ...info };
      updateAudioDeviceList();
      updateAudioMetrics();
      notify?.(null, null, info?.running ? "Motor CoreAudio reaberto" : (info?.error || "Falha ao reabrir CoreAudio"));
    } catch (err) {
      notify?.("Erro CoreAudio", String(err.message || err), null);
    }
  };

  els.resumeAudioBtn?.addEventListener("click", handleReopenAudio);
  els.alertReopenBtn?.addEventListener("click", handleReopenAudio);

  els.resetDeviceBtn?.addEventListener("click", async () => {
    if (!nativeBridge.active) {
      notify?.("Reset Device", "Disponível somente no app nativo macOS.", null);
      return;
    }
    try {
      const info = await nativeBridge.request("resetAudioDevice", {});
      if (info) nativeAudioState = { ...nativeAudioState, ...info };
      updateAudioDeviceList();
      updateAudioMetrics();
      notify?.(null, "Reset Device concluído", info?.running ? "CoreAudio reinicializado" : (info?.error || null));
    } catch (err) {
      notify?.("Erro Reset Device", String(err.message || err), null);
    }
  });

  els.midiInSelect?.addEventListener("change", (e) => {
    state.midiInputId = e.target.value;
    state.enabledMidiInputIds = state.midiInputId === "all" ? null : [state.midiInputId];
    persist();
    updateMidiDeviceList();
    syncNativeMidiConfig();
  });

  els.midiInputsBox?.addEventListener("change", (e) => {
    const cb = e.target.closest('input[type="checkbox"][data-midi-id]');
    if (!cb) return;
    const boxes = [...els.midiInputsBox.querySelectorAll('input[type="checkbox"][data-midi-id]')];
    const checkedIds = boxes.filter((b) => b.checked).map((b) => String(b.dataset.midiId));
    if (checkedIds.length === boxes.length) {
      state.enabledMidiInputIds = null;
      state.midiInputId = "all";
    } else {
      state.enabledMidiInputIds = checkedIds;
      state.midiInputId = checkedIds.length === 1 ? checkedIds[0] : "all";
    }
    if (els.midiInSelect) els.midiInSelect.value = state.midiInputId;
    persist();
    updateSummaryAndAlerts();
    syncNativeMidiConfig();
  });

  els.midiChannelSelect?.addEventListener("change", (e) => { state.midiChannel = e.target.value; persist(); syncNativeMidiConfig(); });
  els.midiOutSelect?.addEventListener("change", (e) => { state.midiOutputId = e.target.value; persist(); syncNativeMidiConfig(); });
  els.midiThruCheck?.addEventListener("change", (e) => { state.midiThru = e.target.checked; persist(); syncNativeMidiConfig(); });

  els.testMidiOutBtn?.addEventListener("click", async () => {
    if (!nativeBridge.active) {
      notify?.("MIDI Out", "Envio CoreMIDI disponível somente no app macOS.", null);
      return;
    }
    if (!state.midiOutputId || state.midiOutputId === "none") {
      notify?.("MIDI Out", "Selecione uma porta de saída MIDI primeiro.", null);
      return;
    }
    try {
      const res = await nativeBridge.request("testMidiOut", { outputId: state.midiOutputId });
      notify?.("MIDI Out", res?.sent ? "Nota de teste C4 enviada via CoreMIDI." : "Não foi possível enviar pela porta selecionada.", null);
    } catch (err) {
      notify?.("Erro MIDI Out", String(err.message || err), null);
    }
  });

  els.rescanMidiBtn?.addEventListener("click", async () => {
    if (!nativeBridge.active) {
      notify?.("CoreMIDI", "Disponível somente no app nativo macOS.", null);
      return;
    }
    try {
      const info = await nativeBridge.request("rescanMidi", {});
      if (info) nativeAudioState = { ...nativeAudioState, ...info };
      updateMidiDeviceList();
      updateAudioDeviceList();
      const count = (nativeAudioState.midiInputs || []).length;
      notify?.("CoreMIDI", `${count} controlador(es) MIDI encontrado(s)`, null);
    } catch (err) {
      notify?.("Erro CoreMIDI", String(err.message || err), null);
    }
  });

  els.panicBtn?.addEventListener("click", () => {
    allNotesOff?.();
    notify?.(null, null, "Pânico: Todas as notas cortadas");
  });

  els.bluetoothMidiBtn?.addEventListener("click", async () => {
    if (nativeBridge.active) {
      try {
        await nativeBridge.request("openBluetoothMidiWindow", {});
        await refreshNativeAudioMidiState();
        notify?.("Bluetooth MIDI", "Janela nativa Bluetooth MIDI aberta para busca e pareamento.", "CoreAudioKit");
        return;
      } catch {
        await nativeBridge.request("openAudioMidiSetup", {}).catch(() => {});
      }
    }
    notify?.("Bluetooth MIDI", "Disponível no app macOS nativo (CoreAudioKit).", "CoreMIDI");
  });

  // MIDI Learn tab handlers
  if (midiLearn?.subscribe) {
    midiLearn.subscribe((snap) => renderLearnTab(snap));
  }

  els.learnModeToggle?.addEventListener("click", () => {
    const next = !(midiLearn?.getMode?.());
    midiLearn?.setMode?.(next);
  });

  els.learnFinishBtn?.addEventListener("click", () => {
    midiLearn?.finish?.();
  });

  els.learnBtn?.addEventListener("click", () => {
    dialog.close();
    midiLearn?.setMode?.(true);
  });

  els.learnTargetBtn?.addEventListener("click", () => {
    const id = els.learnTargetSelect?.value;
    if (id) midiLearn?.armTarget?.(id);
  });

  els.forgetAllBtn?.addEventListener("click", () => {
    if (!forgetArmed) {
      forgetArmed = true;
      els.forgetAllBtn.classList.add("confirm");
      els.forgetAllBtn.textContent = "Confirmar: apagar todos?";
      clearTimeout(forgetConfirmTimer);
      forgetConfirmTimer = setTimeout(() => {
        forgetArmed = false;
        els.forgetAllBtn.classList.remove("confirm");
        els.forgetAllBtn.textContent = "Forget all MIDI assignments";
      }, 4000);
      return;
    }
    clearTimeout(forgetConfirmTimer);
    forgetArmed = false;
    els.forgetAllBtn.classList.remove("confirm");
    els.forgetAllBtn.textContent = "Forget all MIDI assignments";
    midiLearn?.clearAll?.();
    notify?.(null, "MIDI Learn", "Todas as associações MIDI foram apagadas");
  });

  els.learnTableBody?.addEventListener("change", (e) => {
    const row = e.target.closest("tr[data-assign-id]");
    if (!row) return;
    const assignId = row.dataset.assignId;
    const field = e.target.dataset.editField;
    if (!field) return;
    let val = e.target.value;
    if (field === "number") val = Math.max(0, Math.min(127, Number(val) || 0));
    else if (field === "channel") val = val === "all" ? "all" : Math.max(1, Math.min(16, Number(val) || 1));
    midiLearn?.updateAssignment?.(assignId, { [field]: val });
  });

  els.learnTableBody?.addEventListener("click", (e) => {
    const rearmBtn = e.target.closest("[data-learn-rearm]");
    if (rearmBtn) {
      midiLearn?.armTarget?.(rearmBtn.dataset.learnRearm);
      return;
    }
    const remBtn = e.target.closest("[data-learn-remove]");
    if (remBtn) {
      midiLearn?.removeAssignment?.(remBtn.dataset.learnRemove);
    }
  });

  // Audio Routing tab handlers
  els.routingList?.addEventListener("change", (e) => {
    const sel = e.target.closest("select[data-route-sec]");
    if (!sel) return;
    const sec = sel.dataset.routeSec;
    applyRouting({ ...state.routing, [sec]: sel.value });
  });

  els.routingResetBtn?.addEventListener("click", () => {
    applyRouting({ ...DEFAULT_ROUTING });
    notify?.(null, "Audio Routing", "Todas as seções restauradas para Main (1+2)");
  });

  els.copyDiagBtn?.addEventListener("click", async () => {
    const diag = [
      "WorkestraPiano Diagnostics Report:",
      `Native Bridge Active: ${nativeBridge.active}`,
      `Driver Mode: ${state.driverMode}`,
      `CoreAudio Running: ${nativeAudioState.running} (Graph Tier: ${nativeAudioState.graphTier ?? "?"}, Discrete: ${nativeAudioState.discreteGraphActive ?? false})`,
      `Active Audio Output: ${nativeAudioState.activeDeviceName || "Default"} (${nativeAudioState.outputChannels ?? "?"} ch)`,
      `Active Audio Input: ${nativeAudioState.activeInputDeviceName || "Default"}`,
      `Active Out Channels: ${JSON.stringify(nativeAudioState.activeOutputChannels || [])}`,
      `Exclusive Lock: ${nativeAudioState.exclusiveLockApp || "None"}`,
      `CoreAudio Error: ${nativeAudioState.error || "None"} | Warning: ${nativeAudioState.audioWarning || "None"}`,
      `Sample Rate: ${nativeAudioState.sampleRate || 44100} Hz (Supported: ${JSON.stringify(nativeAudioState.supportedSampleRates || [])})`,
      `Buffer Size: ${nativeAudioState.bufferSamples || 256} samples (Supported: ${JSON.stringify(nativeAudioState.supportedBufferSizes || [])})`,
      `Latency: ${(nativeAudioState.latencyMs || 5.8).toFixed(1)} ms`,
      `MIDI Inputs: ${(nativeAudioState.midiInputs || []).map((m) => `${m.name} [${m.id}]`).join(", ") || "None"}`,
      `MIDI Outputs: ${(nativeAudioState.midiOutputs || []).map((m) => `${m.name} [${m.id}]`).join(", ") || "None"}`,
      `Bluetooth MIDI: ${(nativeAudioState.bluetoothMidiDevices || []).map((b) => `${b.name} (${b.connected ? "ok" : "off"})`).join(", ") || "None"}`,
      `MIDI Learn Map Count: ${(midiLearn?.getAssignments?.() || []).map((a) => `${a.targetName}=${formatMidiSource(a)}`).join(" | ") || "Empty"}`,
      `Audio Routing (Prog ${currentProgramNum}): ${JSON.stringify(state.routing)}`,
    ].join("\n");

    let copied = false;
    if (nativeBridge.active) {
      try {
        const res = await nativeBridge.request("copyToClipboard", { text: diag });
        copied = Boolean(res?.copied);
      } catch {
        copied = false;
      }
    }
    if (!copied && navigator.clipboard?.writeText) {
      try {
        await navigator.clipboard.writeText(diag);
        copied = true;
      } catch {
        copied = false;
      }
    }
    notify?.(
      null,
      copied ? null : "Erro ao copiar",
      copied ? "Diagnóstico copiado para a área de transferência" : "Não foi possível acessar a área de transferência"
    );
  });

  els.bufferGrid?.addEventListener("click", (e) => {
    const card = e.target.closest(".buffer-card[data-samples]");
    if (!card || nativeAudioState.bufferSettable === false) return;
    applyBufferSamples(+card.dataset.samples);
  });

  els.perfGrid?.addEventListener("click", (e) => {
    const card = e.target.closest(".buffer-card[data-perf]");
    if (!card) return;
    const mode = card.dataset.perf === "studio" ? "studio" : "live";
    state.perfMode = mode;
    persist();
    onPerfModeChange?.(mode);
    updateAudioMetrics();
    notify?.(null, `Perfil: ${mode === "live" ? "Palco / MacBook" : "Estúdio"}`, "Aplicado em tempo real");
  });

  updateAudioDeviceList();
  updateAudioMetrics();
  updateMidiDeviceList();

  return {
    open(tab = "audio") {
      switchTab(tab);
      button.click();
    },
    switchTab,
    refreshDevices: refreshNativeAudioMidiState,
    getRouting: () => ({ ...state.routing }),
    setRouting: (map, opts) => applyRouting(map, opts),
    setProgramIndex: (idx) => {
      currentProgramNum = Number(idx) + 1;
      renderRoutingTab();
    },
    syncMidiLearnState: syncNativeMidiConfig,
    getState: () => ({ ...state, routing: { ...state.routing }, nativeAudioState }),
  };
}
