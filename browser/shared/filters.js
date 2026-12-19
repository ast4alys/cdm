// Shared diagnostics helper: verbose debug output is opt-in and never receives
// URLs, cookies, headers, or offer payloads.
globalThis.cdmLog = {
  _enabled: false,
  setEnabled(value) { this._enabled = value === true; },
  load(api) {
    if (!api?.storage?.sync?.get) return Promise.resolve();
    return api.storage.sync.get("verboseLogs")
      .then(stored => cdmLog.setEnabled(stored.verboseLogs))
      .catch(() => {});
  },
  debug(...args) { if (cdmLog._enabled) console.debug("cdm[sw]", ...args); },
  info(...args) { console.info("cdm[sw]", ...args); },
  warn(...args) { console.warn("cdm[sw]", ...args); },
  error(...args) { console.error("cdm[sw]", ...args); },
};

const videoExtension = /\.(?:mp4|webm|ogv|mov|m4v|mkv|avi|mpg|mpeg|3gp|3g2|flv|wmv)$/i;
const audioExtension = /\.(?:mp3|m4a|aac|oga|ogg|opus|wav|wave|flac|weba|aif|aiff|wma|caf|ac3|ec3|mid|midi)$/i;

// Pure validation/matching shared by each extension's background and options page.
globalThis.CdmFilters = Object.freeze({
  mediaKind(url, mime = "", filename = "", playerKind = "") {
    let parsed;
    try { parsed = new URL(url); } catch (_) { return ""; }
    if (!["http:", "https:"].includes(parsed.protocol)) return "";
    let pathname = parsed.pathname;
    try { pathname = decodeURIComponent(pathname); } catch (_) {}
    const type = mime.split(";", 1)[0].trim().toLowerCase();
    const fragment = /\.(?:m4s|cmfv|cmfa|ts|m2ts)$/i;
    if (fragment.test(pathname) || fragment.test(filename) ||
        /^(?:video\/mp2t|application\/(?:mp2t|iso\.segment))$/.test(type)) return "";
    if (/^(?:application|audio)\/(?:vnd\.apple\.mpegurl|(?:x-)?mpe?gurl)$/.test(type)) return "hls";
    if (type === "application/dash+xml") return "dash";
    if (type.startsWith("text/") && !["text/plain", "text/xml"].includes(type)) return "";
    if (/^(?:image|font)\//.test(type) || /(?:\/json|\+json|javascript)$/.test(type)) return "";
    if (/\.m3u8?$/i.test(pathname) || /\.m3u8?$/i.test(filename)) return "hls";
    if (/\.mpd$/i.test(pathname) || /\.mpd$/i.test(filename)) return "dash";
    if (/^audio\/[a-z0-9.+-]+$/.test(type)) return "audio";
    if (/^video\/[a-z0-9.+-]+$/.test(type)) return "video";
    if (audioExtension.test(pathname) || audioExtension.test(filename)) return "audio";
    if (videoExtension.test(pathname) || videoExtension.test(filename)) return "video";
    return !type || ["application/octet-stream", "binary/octet-stream", "application/ogg",
      "application/mp4"].includes(type) ? playerKind : "";
  },
  playbackFragment(url, kind, status, headers = [], hasManifest = false) {
    if (!["video", "audio"].includes(kind)) return false;
    const parsed = new URL(url);
    let filename = parsed.pathname.split("/").pop();
    try { filename = decodeURIComponent(filename); } catch (_) {}
    if (/(?:^|[._-])(?:segment|chunk|frag|part|init)(?:[._-]|[0-9]|$)/i.test(filename))
      return true;
    if ([...parsed.searchParams.keys()].some(key =>
        /^(range|bytes|bytestart|byteend|sq)$/i.test(key))) return true;
    if (status === 206) {
      // Content-Range gives the full resource size for ordinary HTTP seeking.
      // Numbered fragments and range-addressed URLs are handled above.
      return hasManifest || this.mediaSize(kind, status, headers) === 0;
    }
    const length = this.mediaSize(kind, status, headers);
    return hasManifest && length > 0 && length < 512 * 1024;
  },
  mediaSize(kind, status, headers = []) {
    if (!["video", "audio"].includes(kind)) return 0;
    let value;
    if (status === 206) {
      const range = headers.find(h => h.name.toLowerCase() === "content-range")?.value;
      const parts = /^bytes\s+([0-9]+)-([0-9]+)\/([0-9]+)$/i.exec(range?.trim() || "");
      if (!parts || Number(parts[1]) > Number(parts[2]) ||
          Number(parts[2]) >= Number(parts[3])) return 0;
      value = Number(parts[3]);
    } else if (status === 200) {
      const length = headers.find(h => h.name.toLowerCase() === "content-length")?.value;
      if (/^[0-9]+$/.test(length?.trim() || "")) value = Number(length);
    }
    return Number.isSafeInteger(value) && value > 0 ? value : 0;
  },
  normalizeSites(input = []) {
    if (!Array.isArray(input) || input.length > 64)
      throw new Error("Use at most 64 excluded hostnames");
    const sites = [...new Set(input.map(value => {
      if (typeof value !== "string") throw new Error("Enter hostname patterns");
      const pattern = value.trim().toLowerCase().replace(/\.$/, "");
      const hostname = pattern.startsWith("*.") ? pattern.slice(2) : pattern;
      if (!hostname || hostname.length > 253 || hostname.split(".").some(label =>
          !/^[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?$/.test(label)))
        throw new Error("Use ASCII/punycode hostnames, optionally prefixed with *.");
      return pattern;
    }))];
    if (new TextEncoder().encode(JSON.stringify(sites)).length > 6000)
      throw new Error("Excluded hostnames exceed the sync storage limit");
    return sites;
  },
  excluded(url, sites) {
    const hostname = new URL(url).hostname.toLowerCase().replace(/\.$/, "");
    return sites.some(pattern => pattern.startsWith("*.")
      ? hostname === pattern.slice(2) || hostname.endsWith(pattern.slice(1))
      : hostname === pattern);
  },
  keys: Object.freeze(["extensionsAllow", "extensionsDeny", "mimeAllow", "mimeDeny"]),
  normalize(input = {}) {
    if (!input || typeof input !== "object" || Array.isArray(input))
      throw new Error("Invalid interception settings");
    const minSizeBytes = input.minSizeBytes === undefined ? 0 : input.minSizeBytes;
    if (!Number.isSafeInteger(minSizeBytes) || minSizeBytes < 0)
      throw new Error("Minimum size must be a nonnegative whole number of bytes");
    const result = {minSizeBytes};
    for (const key of this.keys) {
      const values = input[key] === undefined ? [] : input[key];
      if (!Array.isArray(values) || values.length > 64)
        throw new Error("Each list supports at most 64 entries");
      result[key] = [...new Set(values.map(value => {
        if (typeof value !== "string") throw new Error("List entries must be text");
        const token = value.trim().toLowerCase();
        if (key.startsWith("extensions")) {
          const extension = token.replace(/^\./, "");
          if (!/^[a-z0-9][a-z0-9._+-]{0,63}$/.test(extension))
            throw new Error("Use extension names such as zip or tar.gz");
          return extension;
        }
        if (token !== "*/*" && !/^[a-z0-9!#$&^_.+-]+\/(?:[a-z0-9!#$&^_.+-]+|\*)$/.test(token))
          throw new Error("Use MIME types such as application/pdf or video/*");
        if (token.length > 128) throw new Error("MIME entry is too long");
        return token;
      }))];
    }
    if (new TextEncoder().encode(JSON.stringify(result)).length > 6000)
      throw new Error("Interception settings exceed the sync storage limit");
    return result;
  },
  reason(item, filters) {
    if (filters.minSizeBytes > 0 &&
        (!Number.isFinite(item.totalBytes) || item.totalBytes <= 0))
      return "size is unknown";
    if (filters.minSizeBytes > 0 && item.totalBytes < filters.minSizeBytes)
      return "below the minimum size";
    let name = (item.filename || "").split(/[\\/]/).pop();
    if (!name) {
      try {
        name = new URL(item.finalUrl || item.url).pathname.split("/").pop();
        try { name = decodeURIComponent(name); } catch (_) { /* Match raw name. */ }
      } catch (_) { name = ""; }
    }
    name = name.toLowerCase();
    const mime = (item.mime || "").split(";", 1)[0].trim().toLowerCase();
    const extensionMatches = list => list.some(ext => name.endsWith(`.${ext}`));
    const mimeMatches = list => !!mime && list.some(type => type === mime ||
      type === "*/*" || (type.endsWith("/*") && mime.startsWith(type.slice(0, -1))));
    if (extensionMatches(filters.extensionsDeny) || mimeMatches(filters.mimeDeny))
      return "file type is denied";
    if ((filters.extensionsAllow.length || filters.mimeAllow.length) &&
        !extensionMatches(filters.extensionsAllow) && !mimeMatches(filters.mimeAllow))
      return "file type is not allowed";
    return "";
  }
});
