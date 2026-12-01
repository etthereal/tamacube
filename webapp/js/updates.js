// Where firmware comes from: the copy shipped with this page (web/firmware/) or a GitHub repository's web/firmware/ folder.
// Both have a manifest.json: {version, built, offsets, files: {name: {bytes, md5}}}.
import { md5 } from "./checksums.js";

const SETTINGS_KEY = "tama-emu32-update-source";

export async function loadConfig() {
  try {
    const response = await fetch("config.json", { cache: "no-store" });
    if (response.ok) return await response.json();
  } catch (e) { /* the page works without it */ }
  return {};
}

export function loadSource(config) {
  const defaults = { mode: "bundled", repo: "", branch: "main", path: "web/firmware", ...(config.update || {}) };
  try {
    const saved = JSON.parse(localStorage.getItem(SETTINGS_KEY) || "null");
    if (saved) return { ...defaults, ...saved };
  } catch (e) { /* no storage: use the defaults */ }
  return defaults;
}

export function saveSource(source) {
  try { localStorage.setItem(SETTINGS_KEY, JSON.stringify(source)); } catch (e) { /* no storage */ }
}

export function describeSource(source) {
  return source.mode === "github" && source.repo ? `GitHub: ${source.repo} (${source.branch})` : "this website";
}

export function baseUrl(source) {
  if (source.mode === "github" && source.repo) {
    const path = source.path.replace(/^\/+|\/+$/g, "");
    return `https://raw.githubusercontent.com/${source.repo}/${source.branch}/${path}/`;
  }
  return new URL("firmware/", location.href).href;
}

export async function fetchManifest(source) {
  const url = baseUrl(source) + "manifest.json";
  const response = await fetch(url, { cache: "no-store" });
  if (!response.ok) throw new Error(`Could not read ${url} (${response.status}).`);
  return response.json();
}

// Downloads one firmware file and checks it against the manifest, so a half-uploaded release can never be flashed.
export async function fetchImage(source, manifest, name, progress) {
  const entry = manifest.files && manifest.files[name];
  if (!entry) throw new Error(`${name} is not part of this release.`);
  const response = await fetch(baseUrl(source) + name, { cache: "no-store" });
  if (!response.ok) throw new Error(`Could not download ${name} (${response.status}).`);
  const data = new Uint8Array(await response.arrayBuffer());
  if (data.length !== entry.bytes || md5(data) !== entry.md5)
    throw new Error(`${name} does not match its checksum in the manifest. The release may still be uploading: try again in a minute.`);
  if (progress) progress(name);
  return data;
}

export function offsetOf(manifest, key, fallback) {
  const value = manifest.offsets && manifest.offsets[key];
  return value === undefined ? fallback : typeof value === "string" ? parseInt(value, 16) : value;
}
