// Bounded, metadata-only HLS/DASH inspection. Manifest bytes and signed media
// URLs never leave the caller's memory; public track records contain no URLs.
globalThis.CdmMediaManifest = (() => {
  const MAX_BYTES = 1024 * 1024;
  const MAX_REFERENCES = 4096;
  const LIMITS = Object.freeze({video: 32, audio: 16, subtitle: 16});

  function text(value, limit = 256) {
    return typeof value === "string" && !/[\r\n\0]/.test(value) &&
      new TextEncoder().encode(value).length <= limit ? value : "";
  }

  function integer(value, maximum = Number.MAX_SAFE_INTEGER) {
    const number = typeof value === "number" ? value : Number(value);
    return Number.isSafeInteger(number) && number >= 0 && number <= maximum ? number : 0;
  }

  function cleanFilename(value) {
    if (typeof value !== "string" || /[\r\n\0]/.test(value)) return "";
    let name = value.trim().split(/[\\/]/).pop() || "";
    name = [...name].filter(character => {
      const code = character.codePointAt(0);
      return code > 31 && code !== 127;
    }).join("").trim();
    if (!name || name === "." || name === "..") return "";
    while (new TextEncoder().encode(name).length > 511)
      name = [...name].slice(0, -1).join("");
    return name;
  }

  function contentDispositionFilename(headers = []) {
    const value = headers.find(header =>
      String(header.name || "").toLowerCase() === "content-disposition")?.value;
    if (typeof value !== "string" || value.length > 8192) return "";
    let plain = "", extended = "";
    const parameters = /;\s*([^\s;=]+)\s*=\s*(?:"((?:[^"\\]|\\.)*)"|([^;]*))/g;
    for (const [, key, quoted, token] of value.matchAll(parameters)) {
      const name = (quoted?.replace(/\\(.)/g, "$1") ?? token).trim();
      if (key.toLowerCase() === "filename") plain = cleanFilename(name);
      if (key.toLowerCase() === "filename*") {
        const encoded = /^UTF-8'[^']*'(.*)$/i.exec(name)?.[1];
        if (encoded !== undefined) {
          try { extended = cleanFilename(decodeURIComponent(encoded)); }
          catch (_) { /* Use the regular filename when the encoding is invalid. */ }
        }
      }
    }
    return extended || plain;
  }

  function responseFilename(url, headers = []) {
    const disposition = contentDispositionFilename(headers);
    if (disposition) return disposition;
    try {
      const name = new URL(url).pathname.split("/").pop() || "";
      try { return cleanFilename(decodeURIComponent(name)); }
      catch (_) { return cleanFilename(name); }
    } catch (_) { return ""; }
  }

  function attributes(line) {
    const result = Object.create(null);
    const pattern = /([A-Z0-9-]+)\s*=\s*(?:"([^"]*)"|'([^']*)'|([^,\s>]+))/gi;
    for (let match; (match = pattern.exec(line));)
      result[match[1].toUpperCase()] = match[2] ?? match[3] ?? match[4] ?? "";
    return result;
  }

  function quality(width, height, bandwidth) {
    if (height) return `${height}p`;
    if (width) return `${width}px wide`;
    return bandwidth ? `${Math.round(bandwidth / 1000)} kbps` : "Video";
  }

  function boundedPush(tracks, type, track) {
    if (tracks[type].length >= LIMITS[type]) return;
    tracks[type].push(track);
  }

  function inspectHls(source, references, variants) {
    const lines = source.replace(/^\uFEFF/, "").split(/\r?\n/);
    const tracks = {video: [], audio: [], subtitle: []};
    let isManifest = false, pendingVideo = null, encrypted = false, initialization;
    let hasSegments = false, ended = false, pendingSegment = false;
    for (const raw of lines) {
      const line = raw.trim();
      if (!line) continue;
      if (line === "#EXTM3U") { isManifest = true; continue; }
      if (line.startsWith("#EXTINF:")) {
        hasSegments = true;
        pendingSegment = true;
      }
      if (line.startsWith("#EXT-X-MAP:")) {
        const map = attributes(line.slice(line.indexOf(":") + 1));
        if (map.URI && references.length < MAX_REFERENCES) references.push(map.URI);
        const range = /^([0-9]+)@([0-9]+)$/.exec(map.BYTERANGE || "");
        if (!initialization && map.URI && (!map.BYTERANGE || range))
          initialization = {url: map.URI,
            ...(range ? {length: integer(range[1]), start: integer(range[2])} : {})};
      }
      if (line === "#EXT-X-ENDLIST") ended = true;
      if (line.startsWith("#EXT-X-KEY:") || line.startsWith("#EXT-X-SESSION-KEY:")) {
        const key = attributes(line.slice(line.indexOf(":") + 1));
        if (key.METHOD !== "NONE" && (key.METHOD !== "AES-128" ||
            (key.KEYFORMAT && key.KEYFORMAT !== "identity"))) encrypted = true;
      }
      if (line.startsWith("#EXT-X-STREAM-INF:")) {
        const attr = attributes(line.slice(line.indexOf(":") + 1));
        const bandwidth = integer(attr.BANDWIDTH);
        const resolution = /^([0-9]+)x([0-9]+)$/i.exec(attr.RESOLUTION || "");
        pendingVideo = {bandwidth, fps: Number(attr["FRAME-RATE"]) || 0, audioGroup: text(attr.AUDIO || "", 128), width: integer(resolution?.[1] || ""),
          height: integer(resolution?.[2] || ""), codecs: text(attr.CODECS || "", 256)};
        continue;
      }
      if (line.startsWith("#EXT-X-MEDIA:")) {
        const attr = attributes(line.slice(line.indexOf(":") + 1));
        if (attr.URI && references.length < MAX_REFERENCES) references.push(attr.URI);
        const type = attr.TYPE === "AUDIO" ? "audio" :
          attr.TYPE === "SUBTITLES" ? "subtitle" : "";
        if (!type || !attr.URI) continue;
        const ordinal = tracks[type].length;
        if (ordinal < LIMITS[type]) variants.set(`${type === "audio" ? "a" : "s"}${ordinal}`, attr.URI);
        boundedPush(tracks, type, {id: `${type === "audio" ? "a" : "s"}${ordinal}`,
          ordinal, name: text(attr.NAME || "", 128), language: text(attr.LANGUAGE || "", 32),
          channels: text(attr.CHANNELS || "", 32), group: text(attr["GROUP-ID"] || "", 128),
          isDefault: attr.DEFAULT === "YES", forced: attr.FORCED === "YES"});
        continue;
      }
      if (line.startsWith("#")) continue;
      if (pendingVideo) {
        if (references.length < MAX_REFERENCES) references.push(line);
        const ordinal = tracks.video.length;
        const track = {id: `v${ordinal}.${pendingVideo.bandwidth}`, ordinal,
          ...pendingVideo};
        if (ordinal < LIMITS.video) variants.set(track.id, line);
        track.quality = quality(track.width, track.height, track.bandwidth);
        boundedPush(tracks, "video", track);
        pendingVideo = null;
      } else if (pendingSegment) {
        if (references.length < MAX_REFERENCES) references.push(line);
        pendingSegment = false;
      }
    }
    if (!isManifest || (!hasSegments && !tracks.video.length))
      return {supported: false, reason: "No playable HLS stream found", tracks};
    if (encrypted) return {supported: false, reason: "This HLS encryption or DRM is unsupported", tracks, kind: "hls"};
    if (hasSegments && !ended)
      return {supported: false, reason: "Live HLS downloads are unsupported", tracks, kind: "hls"};
    return {supported: true, reason: "", tracks, kind: "hls", initialization};
  }

  function decodeXml(value) {
    return String(value || "").replace(/&(#x[0-9a-f]+|#[0-9]+|amp|lt|gt|quot|apos);/gi,
      (entity, code) => {
        if (code === "amp") return "&";
        if (code === "lt") return "<";
        if (code === "gt") return ">";
        if (code === "quot") return '"';
        if (code === "apos") return "'";
        const number = code[1].toLowerCase() === "x"
          ? parseInt(code.slice(2), 16) : parseInt(code.slice(1), 10);
        return Number.isInteger(number) && number > 31 && number <= 0x10ffff
          ? String.fromCodePoint(number) : entity;
      });
  }

  function xmlAttributes(tag) {
    const result = Object.create(null);
    const pattern = /([A-Za-z_:][A-Za-z0-9_.:-]*)\s*=\s*(?:"([^"]*)"|'([^']*)')/g;
    for (let match; (match = pattern.exec(tag));)
      result[match[1]] = decodeXml(match[2] ?? match[3] ?? "");
    return result;
  }

  function inspectDash(source) {
    if (!/<MPD(?:\s|>)/i.test(source))
      return {supported: false, reason: "Not a DASH manifest",
        tracks: {video: [], audio: [], subtitle: []}};
    const tracks = {video: [], audio: [], subtitle: []};
    try {
      const adaptationPattern = /<AdaptationSet\b[^>]*>[\s\S]*?<\/AdaptationSet\s*>/gi;
      const adaptations = source.match(adaptationPattern) || [];
      const mpd = xmlAttributes(/<MPD\b[^>]*>/i.exec(source)?.[0] || "");
      if (mpd.type === "dynamic" || (source.match(/<Period\b/g) || []).length > 1)
        return {supported: false, reason: "This DASH presentation is unsupported", tracks, kind: "dash"};
      for (const adaptation of adaptations) {
        const setTag = /^<AdaptationSet\b[^>]*>/i.exec(adaptation)?.[0] || "";
        const set = xmlAttributes(setTag);
        const representations = adaptation.match(/<Representation\b[^>]*?(?:\/>|>[\s\S]*?<\/Representation\s*>)/gi) || [];
        const inherited = adaptation.replace(/<Representation\b[^>]*?(?:\/>|>[\s\S]*?<\/Representation\s*>)/gi, "");
        for (const representation of representations) {
          const attr = {...set, ...xmlAttributes(/^<Representation\b[^>]*>/i.exec(representation)?.[0] || "")};
          const mime = String(attr.mimeType || "").toLowerCase();
          const contentType = String(attr.contentType || "").toLowerCase();
          const type = contentType === "video" || mime.startsWith("video/") ? "video" :
            contentType === "audio" || mime.startsWith("audio/") ? "audio" :
            contentType === "text" || mime.startsWith("text/") ||
              /ttml|webvtt|srt|subtitle/.test(mime) ? "subtitle" : "";
          if (!type || tracks[type].length >= LIMITS[type]) continue;
          // Keep native catalog ordinals even when a track cannot be offered.
          const unsupported = /<ContentProtection\b/i.test(inherited + representation);
          const ordinal = tracks[type].length;
          const bandwidth = integer(attr.bandwidth);
          if (type === "video") {
            const width = integer(attr.width), height = integer(attr.height);
            const [frames, interval = "1"] = String(attr.frameRate || "").split("/");
            const fps = Number(frames) / Number(interval);
            boundedPush(tracks, type, {id: `v${ordinal}.${bandwidth}`, ordinal, bandwidth,
              width, height, fps: fps > 0 && fps <= 1000 ? fps : 0, quality: quality(width, height, bandwidth), unsupported,
              codecs: text(attr.codecs || "", 256)});
          } else {
            boundedPush(tracks, type, {id: `${type === "audio" ? "a" : "s"}${ordinal}`,
              ordinal, unsupported, name: text(attr.name || attr.label || "", 128),
              language: text(attr.lang || "", 32), channels: text(attr.audioSamplingRate || "", 32),
              isDefault: String(attr.default || "").toLowerCase() === "true"});
          }
        }
      }
    } catch (_) {
      return {supported: false, reason: "Malformed DASH manifest", tracks};
    }
    for (const type of Object.keys(tracks))
      tracks[type] = tracks[type].filter(track => !track.unsupported);
    const supported = tracks.video.length + tracks.audio.length > 0;
    return {supported, reason: supported ? "" : "No supported DASH representations",
      tracks, kind: "dash"};
  }

  function inspect(kind, bytes, references = [], variants = new Map()) {
    if (!(bytes instanceof Uint8Array) || bytes.length > MAX_BYTES)
      return {supported: false, reason: "Manifest exceeds the inspection limit",
        tracks: {video: [], audio: [], subtitle: []}};
    let source;
    try { source = new TextDecoder("utf-8", {fatal: true}).decode(bytes); }
    catch (_) { return {supported: false, reason: "Manifest is not UTF-8",
      tracks: {video: [], audio: [], subtitle: []}}; }
    if (new TextEncoder().encode(source).length > MAX_BYTES)
      return {supported: false, reason: "Manifest exceeds the inspection limit",
        tracks: {video: [], audio: [], subtitle: []}};
    return kind === "hls" ? inspectHls(source, references, variants) : kind === "dash" ? inspectDash(source) :
      {supported: false, reason: "Unsupported manifest", tracks: {video: [], audio: [], subtitle: []}};
  }

  function validSelection(candidate, selection) {
    const result = {video: "", audio: "", subtitle: ""};
    if (selection === undefined || selection === null) return result;
    if (!candidate || !["hls", "dash"].includes(candidate.kind) ||
        !selection || typeof selection !== "object" || Array.isArray(selection)) return null;
    for (const type of Object.keys(result)) {
      const id = selection[type] === undefined ? "" : selection[type];
      if (typeof id !== "string" || id.length > 64) return null;
      if (id && !candidate.tracks?.[type]?.some(track => track.id === id)) return null;
      result[type] = id;
    }
    return result;
  }

  return Object.freeze({MAX_BYTES, LIMITS, inspect, contentDispositionFilename,
    responseFilename, validSelection, cleanFilename});
})();
