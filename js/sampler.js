// Synth no modo Sample: 100% nativo em C++ via ponte macOS (sem conversão em JS).
import { nativeBridge, arrayBufferToBase64 } from "./native-bridge.js";

let current = null; // { id, source, key, name, presets, preset }
const knownFonts = new Map();

function readSourceBuffer(source, onProgress) {
  return new Promise((resolve, reject) => {
    if (!source?.file) {
      reject(new Error(`Arquivo não encontrado para ${source?.name || "synth"}`));
      return;
    }
    const fr = new FileReader();
    fr.onprogress = (e) => e.lengthComputable && onProgress(e.loaded / e.total);
    fr.onload = () => resolve(fr.result);
    fr.onerror = () => reject(fr.error);
    fr.readAsArrayBuffer(source.file);
  });
}

function getSourceKey(source) {
  if (!source) return "";
  if (source.nativePath) return source.nativePath;
  if (source.name && source.size) return `${source.name}_${source.size}`;
  return source.name || "default";
}

function normalizePresets(raw) {
  if (!Array.isArray(raw) || !raw.length) {
    return [{ bank: 0, num: 0, name: "Preset 0" }];
  }
  return raw.map((p) => ({
    bank: typeof p.bank === "number" ? p.bank : 0,
    num: typeof p.preset === "number" ? p.preset : (typeof p.num === "number" ? p.num : 0),
    name: String(p.name || "Preset").trim() || "Preset",
  }));
}

export function setQuality(mode) {
  nativeBridge.send("fx", { param: "perfMode", value: mode === "studio" ? "studio" : "live" });
}

export function setActive(on) {
  nativeBridge.send("sectionActive", { section: "synth", layer: "A", on });
}

export const init = () => Promise.resolve();

export async function load(source, onProgress = () => {}, bank = 0, preset = 0) {
  if (!nativeBridge.active) {
    current = {
      id: 0,
      source,
      key: getSourceKey(source),
      name: (source.name || "Bank").replace(/\.(sf2|sf3|sfz|npno|nsmp|nsmp3|nsmp4|wav|aif|aiff|flac|ogg|mp3)$/i, ""),
      presets: [{ bank, num: preset, name: "Preset 0" }],
      preset: { bank, num: preset, name: "Preset 0" },
      nativeRequired: true,
    };
    onProgress(1);
    return info();
  }
  const key = getSourceKey(source);
  onProgress(0.2);
  const nativePath = source.nativePath || null;
  let base64 = null;
  if (!nativePath) {
    const bin = await readSourceBuffer(source, (p) => onProgress(0.2 + p * 0.45));
    base64 = arrayBufferToBase64(bin);
  }
  onProgress(0.75);
  const res = await nativeBridge.request("loadSound", {
    section: "synth",
    layer: "A",
    name: source.name || "synth.sf2",
    path: nativePath,
    base64,
    bank,
    preset,
  });
  if (!res || res.status === "failed") {
    throw new Error(res?.error || `Falha ao carregar "${source.name || "timbre"}" no motor nativo C++.`);
  }
  if (res?.path) source.nativePath = res.path;
  const resolvedKey = getSourceKey(source);
  const outPresets = normalizePresets(res?.presets);
  const activePreset =
    outPresets.find((p) => p.bank === (res?.bank ?? bank) && p.num === (res?.preset ?? preset)) || outPresets[0];
  const fontInfo = {
    id: 1,
    source,
    key: resolvedKey,
    name: (source.name || "Bank").replace(/\.(sf2|sf3|sfz|npno|nsmp|nsmp3|nsmp4|wav|aif|aiff|flac|ogg|mp3)$/i, ""),
    presets: outPresets,
    preset: activePreset,
  };
  knownFonts.set(key, fontInfo);
  knownFonts.set(resolvedKey, fontInfo);
  current = { ...fontInfo };
  onProgress(1);
  return info();
}

export function isInMemory(source) {
  return knownFonts.has(getSourceKey(source));
}

export function unload() {
  current = null;
  nativeBridge.send("unloadSound", { section: "synth", layer: "A" });
}

export async function remove(source) {
  const key = getSourceKey(source);
  knownFonts.delete(key);
  if (current?.key === key || current?.source === source) {
    current = null;
    nativeBridge.send("unloadSound", { section: "synth", layer: "A" });
  }
}

export function selectPreset(bank, num) {
  if (!current) return;
  nativeBridge.send("selectPreset", { section: "synth", layer: "A", bank, preset: num });
  current.preset = current.presets.find((p) => p.bank === bank && p.num === num) ?? { bank, num, name: "" };
}

const info = () => current && {
  name: current.name,
  presets: current.presets,
  preset: current.preset,
  ...(current.nativeRequired ? { nativeRequired: true } : {}),
};
export const loaded = () => current?.source ?? null;
export const state = () => info();