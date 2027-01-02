// Shared Chromium/Firefox background implementation. Only the API alias and
// documented browser API differences are conditional; all policy and wire
// handling stays in this file so the two extensions cannot silently diverge.
const cdmApi = typeof browser !== "undefined" ? browser : chrome;
const CDM_BROWSER = typeof browser !== "undefined" ? "firefox" : "chromium";
const HOST_NAME = "org.cdm.browser";
const YOUTUBE_SESSION_MS = 120000;
const HEADER_WINDOW_MS = 10000;
const MEDIA_TTL_MS = 600000;
const MEDIA_MAX = 64;
const EMPTY_SELECTION = Object.freeze({video: "", audio: "", subtitle: ""});

let hostPort = null;
const pendingOffers = new Map();
const interceptedItems = new Map();
const restoreBypass = new Map();
const extensionSessionStorage = cdmApi.storage.session;
const observedHeaders = new Map();
const responseFilenames = new Map();
const driveRedirects = new Map();
const youtubeSessions = new Map();
let youtubeCaptureGeneration = 0;
const youtubeProbes = new Map();
const youtubeWaiters = new Map();
const youtubeRefreshes = new Map();
const mediaCandidates = new Map();
const mediaInflight = new Map();
const mediaFrames = new Map();
const mediaRequests = new Map();
const dailymotionRedirects = new Map();
const queueDownloads = new Map();
let badgeError = "";

cdmLog.load(cdmApi);

function originFor(url) {
  try {
    const parsed = new URL(url);
    return ["http:", "https:"].includes(parsed.protocol) &&
      !parsed.username && !parsed.password ? parsed.origin : null;
  } catch (_) { return null; }
}

function safeValue(value, limit) {
  return typeof value === "string" && !/[\r\n\0]/.test(value) &&
    new TextEncoder().encode(value).length <= limit ? value : "";
}

function requestId() {
  return crypto.randomUUID();
}

function normalizeOrigins(input) {
  if (!Array.isArray(input) || input.length > 64) throw new Error("Invalid origin policy");
  return [...new Set(input.map(value => {
    const origin = originFor(value);
    if (!origin || origin !== value) throw new Error("Invalid origin policy");
    return origin;
  }))];
}

let sessionSharing = false;
let sessionSharingReady;

function clearSessionContext() {
  observedHeaders.clear();
  for (const candidate of mediaCandidates.values()) candidate.context = {};
}

function refreshSessionSharing() {
  const pending = CdmSessionSharing.enabled(cdmApi).then(enabled => {
    if (sessionSharingReady !== pending) return false;
    if (!enabled) clearSessionContext();
    if (sessionSharing !== enabled) {
      sessionSharing = enabled;
      updateQueueBadge();
    }
    return enabled;
  });
  sessionSharingReady = pending;
  return pending;
}
void refreshSessionSharing();

async function sharesBrowserSession() {
  const pending = sessionSharingReady;
  return await pending && sessionSharingReady === pending;
}

function normalizeSiteModes(input = {}) {
  if (!input || typeof input !== "object" || Array.isArray(input) ||
      Object.keys(input).length > 64) throw new Error("Invalid site mode policy");
  const result = Object.create(null);
  for (const [origin, mode] of Object.entries(input)) {
    if (originFor(origin) !== origin || !["ask", "always", "never"].includes(mode))
      throw new Error("Invalid site mode policy");
    result[origin] = mode;
  }
  return result;
}

const policy = {
  filters: CdmFilters.normalize(), sites: [], modes: Object.create(null),
  authorizationOrigins: new Set(), valid: true
};

function applyStoredPolicy(stored) {
  try {
    const filters = CdmFilters.normalize(stored.interceptionFilters);
    const sites = CdmFilters.normalizeSites(stored.siteExclusions);
    const modes = normalizeSiteModes(stored.siteModes);
    const authorizationOrigins = new Set(normalizeOrigins(stored.authorizationOrigins || []));
    policy.filters = filters;
    policy.sites = sites;
    policy.modes = modes;
    policy.authorizationOrigins = authorizationOrigins;
    policy.valid = true;
    purgeRevokedAuthorization();
  } catch (_) {
    // Invalid or unavailable settings fail closed for automatic interception.
    policy.valid = false;
  }
}

function refreshPolicy() {
  return cdmApi.storage.sync.get(["interceptionFilters", "siteExclusions",
    "siteModes", "authorizationOrigins"])
    .then(applyStoredPolicy).catch(() => { policy.valid = false; });
}
const policyReady = refreshPolicy();

function siteMode(url) {
  return policy.modes[originFor(url) || ""] || "ask";
}

function showSkip(reason) {
  cdmApi.action.setBadgeBackgroundColor({color: "#687785"});
  cdmApi.action.setBadgeText({text: "SKIP"});
  cdmApi.action.setTitle({title: `cdm: left in browser (${reason})`});
}

function automaticDecision(item) {
  const url = item.finalUrl || item.url || "";
  if (!/^https?:\/\//i.test(url) || (item.state && item.state !== "in_progress"))
    return {allowed: false, reason: "unsupported download"};
  if (!policy.valid) return {allowed: false, reason: "filters could not be loaded"};
  const mode = siteMode(url);
  if (mode === "never" || CdmFilters.excluded(url, policy.sites))
    return {allowed: false, reason: "site is excluded"};
  // "Always" bypasses filters for this origin. "Ask" preserves the existing
  // native-offer flow and applies filters; "Never" leaves the file in browser.
  const reason = mode === "always" ? "" : CdmFilters.reason(item, policy.filters);
  return reason ? {allowed: false, reason} : {allowed: true, mode};
}

function youtubeVideoIdFromPage(value) {
  try {
    const page = new URL(value);
    if (page.protocol !== "https:" || !["www.youtube.com", "m.youtube.com",
        "www.youtube-nocookie.com"].includes(page.hostname)) return "";
    const id = page.pathname === "/watch" ? page.searchParams.get("v") || "" :
      page.pathname.startsWith("/embed/") ? page.pathname.slice(7).split("/")[0] : "";
    return /^[A-Za-z0-9_-]{1,32}$/.test(id) ? id : "";
  } catch (_) { return ""; }
}

function clearYouTubeEntry(entry) {
  if (entry?.session) CdmYouTubeSabrCapture.clear(entry.session);
  if (entry) entry.session = null;
}

function youtubeFrameKey(tabId, frameId) {
  return JSON.stringify([tabId, frameId]);
}

function clearYouTubeFrame(key) {
  clearYouTubeEntry(youtubeSessions.get(key));
  youtubeSessions.delete(key);
  const waiter = youtubeWaiters.get(key);
  if (waiter) waiter.finish(false);
}

function clearAllYouTube() {
  for (const entry of youtubeSessions.values()) clearYouTubeEntry(entry);
  youtubeSessions.clear();
  youtubeProbes.clear();
  for (const waiter of [...youtubeWaiters.values()]) waiter.finish(false);
  youtubeWaiters.clear();
}

function observeYouTubePlayback(details) {
  if (details.incognito || !Number.isInteger(details.tabId) || details.tabId < 0 ||
      !Number.isInteger(details.frameId) || details.frameId < 0) return;
  const frame = mediaFrame(details.tabId, details.frameId);
  if (frame.documentId && details.documentId && frame.documentId !== details.documentId) return;
  const key = youtubeFrameKey(details.tabId, details.frameId);
  try {
    const initiator = new URL(details.initiator || details.originUrl ||
      details.documentUrl || "");
    if (!["www.youtube.com", "m.youtube.com", "www.youtube-nocookie.com"]
        .includes(initiator.hostname) || initiator.protocol !== "https:") return;
    const session = CdmYouTubeSabrCapture.parseRequest(details);
    if (!session) return;
    const previous = youtubeSessions.get(key);
    clearYouTubeEntry(previous);
    if (youtubeSessions.size >= 64 && !previous)
      clearYouTubeFrame(youtubeSessions.keys().next().value);
    const entry = {session, at: Date.now(), tabId: details.tabId, frameId: details.frameId,
      generation: ++youtubeCaptureGeneration,
      videoId: youtubeVideoIdFromPage(details.documentUrl || details.originUrl || "")};
    youtubeSessions.set(key, entry);
    settleYouTubeWaiter(key, entry);
  } catch (_) { /* Other requests and malformed playback data are ignored. */ }
}

function youtubeSessionEntry(sender, videoId, after = 0) {
  const key = youtubeFrameKey(sender.tab.id, sender.frameId);
  const entry = youtubeSessions.get(key);
  if (!entry) return null;
  if (Date.now() - entry.at > YOUTUBE_SESSION_MS) {
    clearYouTubeFrame(key);
    return null;
  }
  // Unbound or different-video authorization is never reused after SPA navigation.
  return entry.videoId === videoId && entry.generation > after ? entry : null;
}

function youtubeSession(sender, videoId) {
  return youtubeSessionEntry(sender, videoId)?.session;
}

function forgetOldHeaders() {
  const now = Date.now();
  for (const [url, samples] of observedHeaders) {
    const recent = samples.filter(sample => now - sample.at <= HEADER_WINDOW_MS);
    if (recent.length) observedHeaders.set(url, recent);
    else observedHeaders.delete(url);
  }
}

function purgeRevokedAuthorization() {
  for (const [url, samples] of observedHeaders) {
    const origin = originFor(url);
    if (!policy.authorizationOrigins.has(origin)) {
      for (const sample of samples) delete sample.fields.authorization;
    }
  }
  for (const candidate of mediaCandidates.values()) {
    if (!policy.authorizationOrigins.has(originFor(candidate.url)))
      delete candidate.context?.authorization;
  }
}

async function observeSendHeaders(details) {
  if (details.incognito) return;
  const origin = originFor(details.url || "");
  if (!origin || !await sharesBrowserSession()) return;
  forgetOldHeaders();
  const fields = {};
  for (const header of details.requestHeaders || []) {
    const name = String(header.name || "").toLowerCase();
    if (name === "user-agent") fields.user_agent = safeValue(header.value, 256);
    if (name === "referer") fields.referer = safeValue(header.value, 2048);
    if (name === "origin") fields.origin = safeValue(header.value, 512);
    if (name === "accept") fields.accept = safeValue(header.value, 1024);
    if (name === "authorization" && policy.authorizationOrigins.has(origin))
      fields.authorization = safeValue(header.value, 4096);
  }
  const samples = observedHeaders.get(details.url) || [];
  const mediaRequest = mediaRequests.get(details.requestId);
  samples.push({at: Date.now(), fields, mediaRequest, requestId: details.requestId,
    cookieStoreId: safeValue(details.cookieStoreId || details.storeId || "", 128),
    topLevelSite: originFor(details.topLevelSite || details.documentUrl ||
      details.initiator || details.originUrl || "") || ""});
  observedHeaders.set(details.url, samples.slice(-2));
  if (observedHeaders.size > 128)
    observedHeaders.delete(observedHeaders.keys().next().value);
}

function cookiePart(entry) {
  if (!/^[A-Za-z0-9_.$-]+$/.test(entry.name || "") ||
      typeof entry.value !== "string" || /[;\r\n\0]/.test(entry.value)) return "";
  return `${entry.name}=${entry.value}`;
}

function mergeCookies(reads) {
  const seen = new Set(), parts = [];
  let bytes = 0;
  for (const read of reads) {
    if (read.status !== "fulfilled" || !Array.isArray(read.value)) continue;
    for (const entry of read.value) {
      const part = cookiePart(entry);
      if (!part) continue;
      // Base cookies are read first. A partitioned cookie with the same
      // name/domain/path cannot be represented distinctly in a Cookie header.
      const identity = `${entry.name}\n${entry.domain || ""}\n${entry.path || "/"}`;
      if (seen.has(identity)) continue;
      seen.add(identity);
      bytes += new TextEncoder().encode(part).length + (parts.length ? 2 : 0);
      if (bytes > 4096) return "";
      parts.push(part);
    }
  }
  return parts.join("; ");
}

async function offerContext(item, url) {
  if (item.incognito) return {}; // Private browsing is always excluded.
  const origin = originFor(url);
  const sharing = sessionSharingReady;
  if (!origin || !await sharing || sharing !== sessionSharingReady) return {};
  forgetOldHeaders();
  const samples = observedHeaders.get(url) || [];
  const matching = item.mediaRequest
    ? samples.filter(sample => sample.mediaRequest === item.mediaRequest &&
        sample.requestId === item.requestId)
    : item.mediaScoped ? [] : samples;
  const unused = samples.filter(sample => !matching.includes(sample));
  if (unused.length) observedHeaders.set(url, unused);
  else observedHeaders.delete(url);
  const sample = matching.length === 1 ? matching[0] : null;
  const fields = sample?.fields || {};
  const result = {};
  for (const [field, limit] of [["user_agent", 256], ["referer", 2048],
      ["origin", 512], ["accept", 1024]]) {
    const fallback = field === "referer" ? item.referrer :
      field === "user_agent" ? globalThis.navigator?.userAgent : "";
    const value = safeValue(fields[field], limit) || safeValue(fallback, limit);
    if (value) result[field] = value;
  }
  if (policy.authorizationOrigins.has(origin)) {
    const authorization = safeValue(fields.authorization, 4096);
    if (authorization) result.authorization = authorization;
  }
  try {
    const query = {url};
    const storeId = safeValue(item.cookieStoreId || item.storeId ||
      sample?.cookieStoreId || "", 128);
    const partitioned = CDM_BROWSER === "chromium" ?
      originFor(item.topLevelSite || sample?.topLevelSite || item.referrer || "") : null;
    // Firefox correlates its cookie store; Chromium reads both unpartitioned
    // and partitioned cookies when a top-level site is available.
    if (CDM_BROWSER === "firefox" && storeId) query.storeId = storeId;
    const reads = [cdmApi.cookies.getAll(query)];
    if (CDM_BROWSER === "chromium" && partitioned)
      reads.push(Promise.resolve().then(() => cdmApi.cookies.getAll({url,
        partitionKey: {topLevelSite: partitioned}})));
    const results = await Promise.allSettled(reads);
    const cookie = mergeCookies(results);
    if (cookie) result.cookie = cookie;
  } catch (_) {
    // A cookie lookup failure can leave other request fields available.
  }
  if (sharing !== sessionSharingReady) return {};
  if (!policy.authorizationOrigins.has(origin)) delete result.authorization;
  return result;
}

function publicError(fallback) {
  // Browser/native errors can contain URLs or header values. UI and logs get a
  // bounded generic status instead of displaying potentially secret text.
  return safeValue(fallback, 160) || "cdm browser integration error";
}

function activeDownload(row) {
  return ["queued", "starting", "in_progress", "downloading", "active", "finishing",
    "paused", "resuming"].includes(row.state);
}

function updateQueueBadge() {
  if (badgeError) {
    cdmApi.action.setBadgeBackgroundColor({color: "#a34448"});
    cdmApi.action.setBadgeText({text: "!"});
    cdmApi.action.setTitle({title: `cdm: ${badgeError}`});
    return;
  }
  const active = [...queueDownloads.values()].filter(activeDownload);
  let badge = active.length ? String(active.length) : "";
  if (active.length === 1 && active[0].totalBytes > 0) {
    const percent = Math.max(0, Math.min(100,
      Math.floor(active[0].receivedBytes * 100 / active[0].totalBytes)));
    badge = `${percent}%`;
  }
  if (!active.length && sessionSharing) badge = "ON";
  cdmApi.action.setBadgeBackgroundColor({color: active.length ? "#2276a5" : "#687785"});
  cdmApi.action.setBadgeText({text: badge});
  cdmApi.action.setTitle({title: active.length
    ? `cdm: ${active.length} active download${active.length === 1 ? "" : "s"}`
    : "Core Download Manager"});
}

function showError(message = "Native host error", log = cdmLog.error) {
  badgeError = publicError(message);
  updateQueueBadge();
  log(badgeError);
}

function clearError() {
  badgeError = "";
  updateQueueBadge();
}

function replayKey(url, filename) {
  return `${url}\n${filename}`;
}

function restoreOffer(record) {
  if (!record || !record.canceled || record.restored || record.userTerminal || record.completed)
    return;
  record.restored = true; // Set before calling the API: exactly one restore attempt.
  if (record.requestId) pendingOffers.delete(record.requestId);
  if (record.itemId !== null) interceptedItems.delete(record.itemId);
  const key = replayKey(record.url, record.filename);
  restoreBypass.set(key, Date.now());
  if (restoreBypass.size > 64) restoreBypass.delete(restoreBypass.keys().next().value);
  try {
    const options = {url: record.url};
    if (record.filename) options.filename = record.filename;
    const result = cdmApi.downloads.download(options);
    if (result?.catch) result.catch(() => showError("Could not restore the browser download"));
  } catch (_) { showError("Could not restore the browser download"); }
}

function finishOffer(record, state) {
  if (!record) return;
  if (state === "complete") record.completed = true;
  if (["canceled", "dismissed"].includes(state)) record.userTerminal = true;
  if (state === "error" || state === "failed" || state === "skipped") {
    restoreOffer(record);
    return;
  }
  if (record.requestId) pendingOffers.delete(record.requestId);
  if (record.itemId !== null) interceptedItems.delete(record.itemId);
}

function boundedId(value) {
  if (Number.isSafeInteger(value) && value >= 0) return value;
  return typeof value === "string" && value.length > 0 && value.length <= 128 &&
    !/[\r\n\0]/.test(value) ? value : null;
}

function safeCount(value) {
  return Number.isSafeInteger(value) && value >= 0 ? value : 0;
}

function sanitizeDownload(message) {
  const id = boundedId(message.id ?? message.download_id ?? message.offer_id);
  if (id === null) return null;
  const totalBytes = safeCount(message.total_bytes ?? message.totalBytes);
  const receivedBytes = Math.min(totalBytes || Number.MAX_SAFE_INTEGER,
    safeCount(message.bytes_received ?? message.received_bytes ??
      message.downloaded_bytes ?? message.receivedBytes));
  const speedBps = safeCount(message.speed_bps ?? message.speedBps);
  const etaSeconds = safeCount(message.eta_seconds ?? message.etaSeconds);
  const state = safeValue(message.state || message.status || "unknown", 32).toLowerCase() || "unknown";
  return {id, filename: CdmMediaManifest.cleanFilename(message.filename || message.name || ""),
    state, totalBytes, receivedBytes, speedBps, etaSeconds};
}

function updateQueue(message) {
  const row = sanitizeDownload(message);
  if (!row) return;
  queueDownloads.delete(String(row.id));
  queueDownloads.set(String(row.id), row);
  while (queueDownloads.size > 256) queueDownloads.delete(queueDownloads.keys().next().value);
  updateQueueBadge();
}

function handleNativeMessage(message) {
  if (!message || typeof message.type !== "string") return;
  if (message.type === "hello" || message.type === "hello_reply") return;
  if (message.type === "youtube_context_needed") {
    void replyWithYouTubeContext(message);
    return;
  }
  if (message.type === "download_state") {
    updateQueue(message);
    const state = String(message.state || message.status || "").toLowerCase();
    const record = pendingOffers.get(message.request_id);
    if (record && ["error", "failed"].includes(state)) restoreOffer(record);
    if (record && ["complete", "done"].includes(state)) finishOffer(record, "complete");
    return;
  }
  const record = pendingOffers.get(message.request_id);
  if (message.type === "error") {
    showError("Native host could not process the download");
    if (record) restoreOffer(record);
  } else if (message.type === "offer_skipped") {
    if (record) restoreOffer(record);
    showSkip("site is excluded");
  } else if (message.type === "offer_registered") {
    if (record) {
      record.accepted = true;
      if (record.canceled && !record.erased && cdmApi.downloads.erase) {
        record.erased = true;
        try {
          const erased = cdmApi.downloads.erase({id: record.itemId});
          if (erased?.catch) erased.catch(() => showError("Could not erase the browser history entry"));
        } catch (_) { showError("Could not erase the browser history entry"); }
      }
    }
    clearError();
  } else if (message.type === "offer_state") {
    updateQueue(message);
    if (["error", "failed"].includes(message.state)) {
      restoreOffer(record);
      if (record?.youtubeContext) pendingOffers.delete(message.request_id);
      showError("The cdm download failed", cdmLog.warn);
    } else if (["complete", "dismissed", "canceled"].includes(message.state))
      finishOffer(record, message.state);
  }
}

function connectHost() {
  if (hostPort) return hostPort;
  const port = cdmApi.runtime.connectNative(HOST_NAME);
  hostPort = port;
  port.onMessage.addListener(handleNativeMessage);
  port.onDisconnect.addListener(() => {
    if (hostPort === port) hostPort = null;
    for (const record of [...pendingOffers.values()]) {
      restoreOffer(record);
      if (record.youtubeContext) pendingOffers.delete(record.requestId);
    }
    if (queueDownloads.size) updateQueueBadge();
  });
  const version = safeValue(cdmApi.runtime.getManifest?.().version || "0.4.0.1", 32);
  port.postMessage({type: "hello", protocol: 1, browser: CDM_BROWSER,
    extension_version: version,
    capabilities: ["download_state", "offer_state", "media_selection", "youtube_context"]});
  return port;
}

async function thumbnailBytes(media, url) {
  const source = media.thumbnailUrl;
  const origin = originFor(source);
  const page = originFor(media.pageUrl || media.pageReferrer);
  const youtubeImage = media.youtube && origin === "https://i.ytimg.com";
  if (!origin || !origin.startsWith("https://") ||
      (origin !== page && origin !== originFor(url) && !youtubeImage)) return "";
  if (!await cdmApi.permissions.contains({origins: [origin + "/*"]}).catch(() => false))
    return "";
  try {
    const response = await fetch(source, {credentials: "omit", redirect: "error",
      referrerPolicy: "no-referrer", signal: AbortSignal.timeout(2000)});
    if (!response.ok || !/^image\/(png|jpeg)(?:;|$)/i.test(response.headers.get("content-type") || ""))
      return "";
    const reader = response.body.getReader();
    let bytes = "";
    for (;;) {
      const {done, value} = await reader.read();
      if (done) return btoa(bytes);
      if (bytes.length + value.length > 8192) {
        void reader.cancel().catch(() => {});
        return "";
      }
      bytes += String.fromCharCode(...value);
    }
  } catch (_) { return ""; }
}

function describeMedia(media, url, headers, cover) {
  const transport = media.youtubeSession ? "sabr" :
    ["hls", "dash"].includes(media.kind) ? media.kind : "http";
  const encodeTrack = (track, trackUrl = "") => ({
    id: safeValue(track.id || "", 63),
    transport,
    url: safeValue(trackUrl, 2047),
    codec: safeValue(track.codecs || "", 256),
    width: Number(track.width) || 0,
    height: Number(track.height) || 0,
    fps: Number(track.fps) || 0,
    bitrate: Number(track.bandwidth) || 0,
    language: safeValue(track.language || "", 32),
    label: safeValue(track.name || track.quality || "", 128),
    default: track.isDefault === true,
    forced: track.forced === true,
    ...(track.initialization ? {initialization: track.initialization} : {})
  });
  const urls = renditionUrls.get(media);
  const initialization = manifestInitialization.get(media);
  const tracks = (kind, limit) => (media.tracks?.[kind] || []).slice(0, limit)
    .map(track => encodeTrack(track, urls?.get(track.id) || ""));
  const video = tracks("video", 32), audio = tracks("audio", 16);
  if (!video.length && media.kind !== "audio")
    video.push(encodeTrack({height: media.youtubeHeight,
      quality: media.quality, initialization},
      media.youtubeSession?.url || url));
  if (!audio.length && (media.kind === "audio" || media.audioUrl || media.youtubeSession))
    audio.push(encodeTrack({initialization: media.kind === "audio" ? initialization : undefined}, media.audioUrl || media.youtubeSession?.url || url));
  return {
    version: 1,
    ...(cover ? {cover_base64: cover} : {}),
    page_url: safeValue(media.pageUrl || media.pageReferrer || "", 2047),
    title: safeValue(media.title || "", 384),
    author: safeValue(media.author || "", 256),
    thumbnail_url: safeValue(media.thumbnailUrl || "", 2047),
    duration: Number(media.duration) || 0,
    video_tracks: video, audio_tracks: audio, subtitle_tracks: tracks("subtitle", 16),
    request_headers: {scope_origin: originFor(url), ...headers}
  };
}

// A desktop-armed tab carries a short-lived correlation token in its fragment.
const refreshTabs = new Map();
const REFRESH_WINDOW_MS = 120000;
let restoringRefreshTabs = !!extensionSessionStorage;
let refreshWrite = Promise.resolve();
const refreshReady = (async () => {
  try {
    const stored = await extensionSessionStorage?.get("refreshTabs");
    for (const [tabId, wait] of stored?.refreshTabs || []) {
      if (wait.until > Date.now()) refreshTabs.set(tabId, wait);
    }
  } catch (_) { /* Navigation can still arm recovery in this worker. */ }
  finally { restoringRefreshTabs = false; }
})();

function saveRefreshTabs() {
  if (!extensionSessionStorage) return;
  for (const [tabId, wait] of refreshTabs) {
    if (wait.until <= Date.now()) refreshTabs.delete(tabId);
  }
  const snapshot = [...refreshTabs].map(([tabId, wait]) => [tabId, {...wait}]);
  refreshWrite = refreshWrite.then(() => extensionSessionStorage.set({refreshTabs: snapshot}))
    .catch(() => {});
}

function trackRefreshPage(details) {
  if (details.frameId !== 0) return;
  if (restoringRefreshTabs) {
    void refreshReady.then(() => trackRefreshPage(details));
    return;
  }
  const {tabId, url} = details;
  const fragment = originFor(url) ? new URL(url).hash.slice(1) : "";
  const prefix = /(?:^|&)cdm-refresh=(refresh-[a-f0-9]{16}-)(?:&|$)/.exec(fragment)?.[1];
  if (prefix && prefix !== refreshTabs.get(tabId)?.prefix) {
    refreshTabs.set(tabId, {prefix, until: Date.now() + REFRESH_WINDOW_MS, used: false});
    saveRefreshTabs();
  } else if (!prefix && refreshTabs.delete(tabId)) {
    saveRefreshTabs();
  }
}

function observingRefreshRequests() {
  return restoringRefreshTabs || [...refreshTabs.values()].some(
    wait => !wait.used && wait.until > Date.now());
}

function refreshPrefix(tabId) {
  const wait = refreshTabs.get(tabId);
  return wait && !wait.used && wait.until > Date.now() ? wait.prefix : "";
}

async function offerDownload(item, url, options = {}) {
  const {automatic = false, media = null, selection = null, record = null, current} = options;
  if (!media) await refreshReady;
  const observed = observedDownloadResponse(item, url);
  const directTab = Number.isInteger(item.tabId) && item.tabId >= 0;
  const tabId = directTab ? item.tabId : observed?.tabId;
  const prefix = !media && !item.incognito && (directTab || !observed?.ambiguous)
    ? refreshPrefix(tabId) : "";
  if (prefix) {
    refreshTabs.get(tabId).used = true;
    saveRefreshTabs();
  }
  const id = prefix + requestId();
  const response = record ? null : observedDownloadResponse(item, url);
  const observedName = response?.filename;
  const entry = record || {itemId: null, url,
    filename: observedName || CdmMediaManifest.cleanFilename(item.filename || ""),
    totalBytes: response?.totalBytes, canceled: false,
    restored: false, accepted: false, userTerminal: false, completed: false};
  entry.requestId = id;
  pendingOffers.set(id, entry);
  try {
    if (automatic && (siteMode(url) === "never" || CdmFilters.excluded(url, policy.sites))) {
      restoreOffer(entry);
      showSkip("site is excluded");
      return false;
    }
    const sharing = sessionSharingReady;
    let context = media ? {...media.context} : await offerContext(item, url);
    if (media && await sharesBrowserSession()) {
      const refreshed = await offerContext({referrer: media.pageUrl || "", mediaScoped: true,
        cookieStoreId: media.cookieStoreId}, url);
      context = {...context, ...refreshed};
    }
    const cover = media?.thumbnailUrl ? await thumbnailBytes(media, url) : "";
    if (Object.keys(context).length && (!await sharing || sharing !== sessionSharingReady))
      context = {};
    if (!policy.authorizationOrigins.has(originFor(url))) delete context.authorization;
    if (media?.youtubeSession) {
      const userAgent = typeof navigator === "undefined" ? "" : safeValue(navigator.userAgent, 256);
      context = {...context, referer: media.pageReferrer || "",
        ...(userAgent ? {user_agent: userAgent} : {})};
    }
    if (current && !current()) {
      pendingOffers.delete(id);
      return false;
    }
    if (!media && !suggestedDownloadFilename(entry.filename)) {
      // The browser can commit its filename while cancellation and cookie
      // capture are in flight. Reuse its metadata without making an HTTP request.
      let latest;
      if (record && !item.incognito && typeof cdmApi.downloads.search === "function")
        latest = await cdmApi.downloads.search({id: record.itemId}).then(
          results => results?.[0], () => null);
      const response = observedDownloadResponse(item, url);
      entry.filename = response?.filename ||
        suggestedDownloadFilename(latest?.filename) || entry.filename;
    }
    if (sharing !== sessionSharingReady) context = {};
    if (!policy.authorizationOrigins.has(originFor(url))) delete context.authorization;
    const port = connectHost();
    if (media?.youtubeContext) entry.youtubeContext = media.youtubeContext;
    port.postMessage({type: "set_site_exclusions", sites: policy.sites});
    port.postMessage({
      type: media ? "media_offer" : "download_offer",
      ...(media ? {kind: media.kind === "audio" ? "video" : media.kind,
        media_descriptor: describeMedia(media, url, context, cover)} : {}),
      ...(media?.audioUrl ? {hls_audio_url: media.audioUrl} : {}),
      ...(media?.youtubeItag ? {youtube_itag: media.youtubeItag} : {}),
      ...(media?.youtubeSession ? {youtube_sabr_url: media.youtubeSession.url,
        youtube_request: media.youtubeSession.request,
        youtube_height: media.youtubeHeight} : {}),
      ...(media && ["hls", "dash"].includes(media.kind)
        ? {selection: selection || {...EMPTY_SELECTION}} : {}),
      automatic, request_id: id, url,
      referrer: media?.playbackReferrer || media?.pageReferrer || context.referer || "",
      filename: entry.filename, mime: safeValue(item.mime || "", 128),
      ...(suggestedDownloadFilename(entry.filename) ? {suggested_filename: entry.filename} : {}),
      total_bytes: item.totalBytes > 0 ? item.totalBytes : entry.totalBytes || 0,
      browser: CDM_BROWSER, ...context
    });
    return true;
  } catch (_) {
    restoreOffer(entry);
    if (!entry.canceled) {
      pendingOffers.delete(id);
      if (entry.itemId !== null) interceptedItems.delete(entry.itemId);
    }
    showError("Could not contact the cdm native host");
    return false;
  }
}

// Firefox can report the original URL in downloads.onCreated. Use only a
// redirect observed in this browser store and read cookies for the target URL.
function downloadTarget(item) {
  if (item.finalUrl || item.incognito) return item.finalUrl || item.url || "";
  const response = observedDownloadResponse(item, item.url || "");
  if (response && !response.ambiguous && refreshPrefix(response.tabId))
    return response.finalUrl;
  const key = JSON.stringify([item.cookieStoreId || "", item.url]);
  const redirect = driveRedirects.get(key);
  return redirect && Date.now() - redirect.at < HEADER_WINDOW_MS ? redirect.url : item.url || "";
}

function downloadResponseKey(store, url) {
  // Firefox can omit the default store in webRequest, but include it in DownloadItem.
  return JSON.stringify([store === "firefox-default" ? "" : store || "", url.split("#")[0]]);
}

function observedDownloadResponse(item, url) {
  const response = !item.incognito && responseFilenames.get(downloadResponseKey(item.cookieStoreId, url));
  return response && Date.now() - response.at < HEADER_WINDOW_MS ? response : null;
}

function suggestedDownloadFilename(value) {
  const filename = CdmMediaManifest.cleanFilename(value);
  return /^(?:download|file|index)(?:\(\d+\))?$/i.test(filename) ? "" : filename;
}

function downloadFilename(item, url, observedName) {
  return observedName ||
    suggestedDownloadFilename(item.filename) ||
    CdmMediaManifest.responseFilename(url);
}

function beginAutomatic(item) {
  const id = item.id;
  if (!Number.isSafeInteger(id) || id < 0 || interceptedItems.has(id)) return null;
  const url = downloadTarget(item);
  const response = observedDownloadResponse(item, url);
  const observedName = response?.filename;
  const filename = downloadFilename(item, url, observedName);
  const browserName = CdmMediaManifest.cleanFilename(item.filename || "");
  if (restoreBypass.delete(replayKey(url, browserName)) ||
      restoreBypass.delete(replayKey(url, filename)))
    return null;
  const totalBytes = item.totalBytes > 0 ? item.totalBytes : response?.totalBytes;
  const decision = automaticDecision({...item, filename, totalBytes});
  if (url !== (item.finalUrl || item.url) &&
      !automaticDecision({...item, finalUrl: url, filename, totalBytes}).allowed) return null;
  if (!decision.allowed) {
    if (decision.reason !== "unsupported download") showSkip(decision.reason);
    return null;
  }
  const record = {itemId: id, url, filename, totalBytes,
    item: {...item}, canceled: false,
    restored: false, accepted: false, userTerminal: false, completed: false};
  interceptedItems.set(id, record);
  while (interceptedItems.size > 128)
    interceptedItems.delete(interceptedItems.keys().next().value);
  // This call happens before any Promise, cookie read, or header capture.
  let cancellation;
  try { cancellation = cdmApi.downloads.cancel(id); }
  catch (_) {
    interceptedItems.delete(id);
    showError("Could not cancel the browser download");
    return null;
  }
  record.ready = Promise.resolve(cancellation).then(async () => {
    record.canceled = true;
    await offerDownload(record.item, url, {automatic: true, record});
    record.item = null; // Only replay-safe URL/filename remain pending.
  }).catch(() => {
    interceptedItems.delete(id);
    showError("Could not cancel the browser download");
  });
  return record;
}

// Chromium can cancel before a filename is committed. The listener is
// deliberately synchronous: suggest() is called exactly once now, so returning
// true (the async-suggest convention) would be incorrect.
if (CDM_BROWSER === "chromium" && cdmApi.downloads.onDeterminingFilename) {
  cdmApi.downloads.onDeterminingFilename.addListener((item, suggest) => {
    const record = beginAutomatic(item);
    if (record && typeof suggest === "function") {
      try {
        if (suggestedDownloadFilename(record.filename))
          suggest({filename: record.filename, conflictAction: "uniquify"});
        else
          suggest();
      }
      catch (_) { /* Cancellation still owns the interception. */ }
    }
    return false;
  });
}

// Firefox uses onCreated as its early fallback. Chromium also keeps this for
// browser versions/situations where onDeterminingFilename was not dispatched.
cdmApi.downloads.onCreated.addListener(async item => {
  if (interceptedItems.has(item.id)) return;
  await refreshReady;
  // Chromium may announce creation before it has decided the filename.
  // Leave this item to the filename listener so cancellation preserves its name.
  if (CDM_BROWSER === "chromium" && cdmApi.downloads.onDeterminingFilename &&
      !suggestedDownloadFilename(item.filename) &&
      !observedDownloadResponse(item, downloadTarget(item))) return;
  await refreshPolicy();
  if (interceptedItems.has(item.id)) return;
  const record = beginAutomatic(item);
  if (record?.ready) await record.ready;
});

cdmApi.action.setTitle({title: "Core Download Manager"});
cdmApi.action.onClicked?.addListener(async () => {
  // For embedders that disable the default popup.
  if (!sessionSharing && await CdmSessionSharing.request(cdmApi).catch(() => false))
    await refreshSessionSharing();
});

cdmApi.runtime.onInstalled.addListener(async () => {
  // Upgrades from the options-based release may have a persisted registration.
  await cdmApi.scripting?.unregisterContentScripts?.({ids: ["cdm-media-overlay"]}).catch(() => {});
  try {
    if (CDM_BROWSER === "chromium") {
      await new Promise(resolve => cdmApi.contextMenus.removeAll(() => resolve()));
    } else await cdmApi.contextMenus.removeAll();
    cdmApi.contextMenus.create({id: "cdm-download-link", title: "Download link with cdm",
      contexts: ["link"], targetUrlPatterns: ["http://*/*", "https://*/*"]});
    cdmApi.contextMenus.create({id: "cdm-download-page", title: "Download page with cdm",
      contexts: ["page"], documentUrlPatterns: ["http://*/*", "https://*/*"]});
    cdmApi.contextMenus.create({id: "cdm-download-all-links", title: "Download all links with CDM",
      contexts: ["page", "link", "video", "audio", "image"],
      documentUrlPatterns: ["http://*/*", "https://*/*"]});
  } catch (_) { showError("Could not create the context menu"); }
});

cdmApi.contextMenus.onClicked.addListener(async (info, tab) => {
  if (info.menuItemId === "cdm-download-all-links") {
    await offerPageLinks(tab, info.pageUrl);
    return;
  }
  const url = info.menuItemId === "cdm-download-link" ? info.linkUrl :
    info.menuItemId === "cdm-download-page" ? info.pageUrl || tab?.url : "";
  if (!originFor(url)) return;
  if (!tab?.incognito && !sessionSharing &&
      await CdmSessionSharing.request(cdmApi).catch(() => false))
    await refreshSessionSharing();
  await offerDownload({referrer: info.pageUrl || "", tabId: tab?.id, incognito: !!tab?.incognito}, url);
});

// Runs in the top frame's isolated world. Keep it self-contained for scripting.
function collectPageLinks(expectedPage) {
  if (location.href !== expectedPage) return null;
  const urls = new Map();
  const compact = value => (value || "").trim().replace(/\s+/g, " ").slice(0, 120);
  const encoder = new TextEncoder();
  let bytes = 128; // JSON envelope and array delimiters.
  let truncated = false;
  for (const element of document.querySelectorAll("a[href], video, audio, img, source[src], track[src]")) {
    for (const candidate of [element.currentSrc, element.getAttribute(
      element.localName === "a" ? "href" : "src")]) {
      const raw = candidate?.trim();
      if (!raw || raw === "#") continue;
      let url;
      try { url = new URL(raw, document.baseURI); } catch (_) { continue; }
      if (!["http:", "https:"].includes(url.protocol) || url.username || url.password ||
          (!url.hash && url.href.endsWith("#")) || urls.has(url.href)) continue;
      if (encoder.encode(url.href).length > 2047) {
        truncated = true;
        continue;
      }
      let entry = url.href;
      if (element.localName === "a") {
        const labels = [element.innerText, element.getAttribute("title"),
          element.getAttribute("aria-label")].map(compact).filter(Boolean);
        const label = compact([...new Set(labels)].join(" · "));
        const download = compact(element.getAttribute("download"));
        const activity = element.closest?.(".activity, [data-activityname], .activity-item");
        const badge = compact(activity?.querySelector(".badge, .activitybadge, .resourcelinkdetails")?.textContent);
        if (label || download || badge) entry = {url: url.href, label, download, badge};
      }
      const size = encoder.encode(JSON.stringify(entry)).length + 1;
      if (urls.size === 500 || bytes + size > 512 * 1024) {
        return {urls: [...urls.values()], truncated: true};
      }
      urls.set(url.href, entry);
      bytes += size;
    }
  }
  return {urls: [...urls.values()], truncated};
}

async function offerPageLinks(tab, pageUrl) {
  const expectedPage = tab?.url || pageUrl;
  if (!Number.isInteger(tab?.id) || !originFor(expectedPage)) return;
  try {
    const injected = await cdmApi.scripting.executeScript({
      target: {tabId: tab.id}, func: collectPageLinks, args: [expectedPage]
    });
    const batch = injected?.[0]?.result;
    if (!batch) return showError("The page changed before CDM could collect links");
    if (!batch.urls.length) return showError("No downloadable links found on this page");
    // Explicit link-list handoff, including when browser session sharing is on.
    const reply = await cdmApi.runtime.sendNativeMessage(HOST_NAME,
      {type: "batch_add", urls: batch.urls, truncated: batch.truncated});
    if (reply?.type !== "batch_opened") return showError("Could not open CDM Batch Add");
    clearError();
  } catch (_) {
    showError("Could not send page links to CDM");
  }
}

function pruneMedia() {
  for (const [key, value] of mediaCandidates) {
    if (Date.now() - value.at > MEDIA_TTL_MS) {
      if (value.youtube) CdmYouTubeSabrCapture.clear(value.youtubeSession);
      mediaCandidates.delete(key);
    }
  }
  const now = Date.now();
  for (const [key, at] of restoreBypass)
    if (now - at > 30000) restoreBypass.delete(key);
}

async function probeYouTube(sender) {
  if (!CdmYouTubeProbe.isYouTubePage(sender.url) || !sender.tab?.id) return null;
  const injected = await cdmApi.scripting.executeScript({
    target: {tabId: sender.tab.id, frameIds: [sender.frameId]},
    world: "MAIN", func: CdmYouTubeProbe.pageProbe
  });
  const result = injected?.[0]?.result;
  // pageProbe checks MAIN-world location against its player response. This is
  // essential because MessageSender.url can be stale after SPA navigation.
  const expectedId = result?.videoId;
  if (typeof expectedId !== "string" || !/^[A-Za-z0-9_-]{1,32}$/.test(expectedId) ||
      !Array.isArray(result.formats)) return null;
  const title = safeValue(result.title, 180) || "Video";
  const formats = [];
  for (const format of result.formats.slice(0, 16)) {
    if (!Number.isInteger(format.itag) || format.itag < 0 ||
        !safeValue(format.quality, 32) || format.mime !== "video/mp4" ||
        !Number.isSafeInteger(format.totalBytes) || format.totalBytes < 0) continue;
    if (format.adaptive === true) {
      formats.push({...format, url: `https://www.youtube.com/watch?v=${expectedId}`});
      continue;
    }
    if (!safeValue(format.url, 2047)) continue;
    let endpoint;
    try { endpoint = new URL(format.url); } catch (_) { continue; }
    const host = endpoint.hostname;
    if (endpoint.protocol !== "https:" || endpoint.username || endpoint.password ||
        (endpoint.port && endpoint.port !== "443") || host === "localhost" ||
        host.endsWith(".localhost") || host.endsWith(".local") || host.endsWith(".internal") ||
        /^[0-9.]+$/.test(host) || host.includes(":")) continue;
    formats.push(format);
  }
  const audioSizes = new Map();
  if (Array.isArray(result.audioSizes)) {
    for (const entry of result.audioSizes.slice(0, 4)) {
      if (Array.isArray(entry) && [140, 251, 250, 249].includes(entry[0]) &&
          Number.isSafeInteger(entry[1]) && entry[1] > 0) audioSizes.set(entry[0], entry[1]);
    }
  }
  return {videoId: expectedId, title, formats, audioSizes,
    author: safeValue(result.author || "", 256),
    thumbnailUrl: originFor(result.thumbnailUrl) ? safeValue(result.thumbnailUrl, 2047) : "",
    duration: Number(result.duration) || 0};
}

function youtubeFilename(title, quality) {
  const stem = title.replace(/[\\/\x00-\x1f\x7f]/g, "_").trim().slice(0, 120) || "Video";
  return `${stem} ${quality}.mp4`;
}

async function validateCurrentYouTube(sender, expectedId) {
  let currentSender = sender;
  if (sender.frameId === 0 && cdmApi.tabs?.get) {
    const tab = await cdmApi.tabs.get(sender.tab.id).catch(() => null);
    if (!tab || tab.incognito || youtubeVideoIdFromPage(tab.url || "") !== expectedId) return null;
    currentSender = {...sender, url: tab.url, tab: {...sender.tab, ...tab}};
  }
  const found = await probeYouTube(currentSender).catch(() => null);
  return found?.videoId === expectedId ? {found, sender: currentSender} : null;
}

async function settleYouTubeWaiter(key, entry) {
  const waiter = youtubeWaiters.get(key);
  if (!waiter || waiter.done || entry.generation <= waiter.after ||
      (entry.videoId && entry.videoId !== waiter.videoId)) return;
  const valid = await validateCurrentYouTube(waiter.sender, waiter.videoId);
  if (youtubeSessions.get(key) !== entry || waiter.done) return;
  if (valid) {
    entry.videoId = waiter.videoId; // Binding does not extend the original expiry.
    waiter.finish(true);
  }
}

function refreshYouTubeSession(sender, videoId, after = 0) {
  if (youtubeSessionEntry(sender, videoId, after)) return Promise.resolve(true);
  const key = youtubeFrameKey(sender.tab.id, sender.frameId);
  const frame = mediaFrame(sender.tab.id, sender.frameId);
  if (youtubeRefreshes.has(key)) return youtubeRefreshes.get(key);
  const task = (async () => {
    const valid = await validateCurrentYouTube(sender, videoId);
    if (!valid || !currentMediaFrame(sender.tab.id, sender.frameId, frame)) return false;
    const currentSender = valid.sender;
    if (youtubeSessionEntry(sender, videoId, after)) return true;
    const unbound = youtubeSessions.get(key);
    if (unbound && !unbound.videoId && unbound.generation > after &&
        Date.now() - unbound.at <= YOUTUBE_SESSION_MS) {
      // The request was genuinely observed within the original TTL; only its
      // page/video relationship was missing. Validate the player before binding.
      unbound.videoId = videoId;
      return true;
    }
    let resolveWaiter;
    const waiter = {videoId, sender: currentSender, after, done: false, timer: null,
      promise: new Promise(resolve => { resolveWaiter = resolve; })};
    waiter.finish = result => {
      if (waiter.done) return;
      waiter.done = true;
      clearTimeout(waiter.timer);
      if (youtubeWaiters.get(key) === waiter) youtubeWaiters.delete(key);
      resolveWaiter(result === true);
    };
    youtubeWaiters.set(key, waiter);
    waiter.timer = setTimeout(() => waiter.finish(false), 6500);
    // A concurrent playback request can satisfy the waiter without a nudge.
    const existing = youtubeSessions.get(key);
    if (existing) settleYouTubeWaiter(key, existing);
    try {
      const nudged = await cdmApi.scripting.executeScript({
        target: {tabId: sender.tab.id, frameIds: [sender.frameId]},
        world: "MAIN", func: CdmYouTubeProbe.playbackNudge, args: [videoId]
      });
      const result = nudged?.[0]?.result;
      if (result && result.videoId !== videoId) waiter.finish(false);
      // If a mocked/older page has no nudge function, a freshly bound request
      // observed during the probe is still usable; otherwise wait for events.
    } catch (_) { waiter.finish(false); }
    return waiter.promise;
  })().finally(() => youtubeRefreshes.delete(key));
  youtubeRefreshes.set(key, task);
  return task;
}

async function replyWithYouTubeContext({request_id, challenge}) {
  const port = hostPort;
  if (!port || !Number.isInteger(challenge) || challenge < 1 || challenge > 0xffffffff) return;
  const reply = {type: "youtube_context", request_id, challenge};
  const record = pendingOffers.get(request_id);
  const source = record?.youtubeContext;
  try {
    if (source?.current() && await refreshYouTubeSession(source.sender, source.videoId, source.generation) &&
        source.current() && pendingOffers.get(request_id) === record) {
      const latest = youtubeSessionEntry(source.sender, source.videoId, source.generation);
      const selected = CdmYouTubeSabrCapture.select(latest?.session, source.format.itag, source.format);
      if (selected) {
        source.generation = latest.generation;
        reply.youtube_sabr_url = selected.url;
        reply.youtube_request = selected.request;
      }
    }
  } catch (_) { /* Report an unavailable capture to the waiting daemon. */ }
  if (hostPort === port) {
    try { port.postMessage(reply); } catch (_) { /* Disconnected. */ }
  }
}

const dailymotionPlayers = new Set(["https://geo.dailymotion.com",
  "https://www.dailymotion.com", "https://dailymotion.com"]);

function dailymotionStream(candidate) {
  if (candidate.kind !== "hls") return false;
  const host = new URL(candidate.url).hostname;
  return host === "dailymotion.com" || host.endsWith(".dailymotion.com") ||
    host === "dmcdn.net" || host.endsWith(".dmcdn.net");
}

function dailymotionMasterUrl(url) {
  if (!originFor(url)) return false;
  const parsed = new URL(url);
  return (parsed.hostname === "dailymotion.com" || parsed.hostname.endsWith(".dailymotion.com")) &&
    parsed.pathname.startsWith("/cdn/manifest/video/");
}

function observeMediaRedirect(details) {
  if (!details.incognito && details.method === "GET" &&
      originFor(details.url) === "https://drive.google.com" &&
      originFor(details.redirectUrl) === "https://drive.usercontent.google.com" &&
      safeValue(details.url, 2047) && safeValue(details.redirectUrl, 2047)) {
    const key = JSON.stringify([details.cookieStoreId || "", details.url]);
    driveRedirects.set(key, {url: details.redirectUrl, at: Date.now()});
    if (driveRedirects.size > 128) driveRedirects.delete(driveRedirects.keys().next().value);
  }
  if (details.incognito || details.tabId < 0 || !dailymotionMasterUrl(details.url)) return;
  dailymotionRedirects.set(details.requestId, {
    tabId: details.tabId, frameId: details.frameId, at: Date.now()
  });
  if (dailymotionRedirects.size > MEDIA_MAX)
    dailymotionRedirects.delete(dailymotionRedirects.keys().next().value);
}

function dailymotionTrack(candidate) {
  if (!dailymotionStream(candidate)) return null;
  return /\/video\/fmp4\/(\d+)\/(aac|h264)_[^/]+\//.exec(new URL(candidate.url).pathname);
}

function dailymotionPlaylistRank(candidate) {
  if (candidate.supported === false) return -1;
  const resolutions = candidate.tracks?.video.length || 0;
  if (resolutions) return 4 + resolutions;
  if (dailymotionTrack(candidate)?.[2] === "h264") return 4;
  if (candidate.tracks) return 3;
  if (new URL(candidate.url).hostname.endsWith(".dmcdn.net") &&
      /\/video\/fmp4\//.test(new URL(candidate.url).pathname)) return 1;
  return candidate.masterRedirect || dailymotionMasterUrl(candidate.url) ? 2 : 0;
}

function playerOrigin(candidate) {
  const origin = candidate.publicPlayerOrigin;
  return dailymotionPlayers.has(origin) ? origin : "https://geo.dailymotion.com";
}

function publicMedia(candidate) {
  const row = {id: candidate.id, kind: candidate.kind, mime: candidate.mime,
    filename: candidate.filename, title: candidate.title || "", totalBytes: candidate.totalBytes || 0,
    quality: candidate.quality || "", refreshRequired: candidate.refreshRequired === true,
    supported: candidate.supported !== false,
    reason: safeValue(candidate.reason || "", 160)};
  if (["hls", "dash"].includes(candidate.kind))
    row.tracks = candidate.tracks || {video: [], audio: [], subtitle: []};
  row.tabId = candidate.tabId;
  row.frameId = candidate.frameId;
  return row;
}

// This function also runs in the player's isolated world. Keep it self-contained.
async function loadPlaylist(url, limit, authenticated, authorization, expectedOrigin) {
  if (expectedOrigin && location.origin !== expectedOrigin) return null;
  const controller = typeof AbortController === "function" ? new AbortController() : null;
  const timer = setTimeout(() => controller?.abort(), 8000);
  try {
    const response = await fetch(url, {method: "GET", cache: "no-store",
      credentials: authenticated ? "include" : "omit",
      redirect: authenticated ? "error" : "follow",
      referrerPolicy: "origin",
      ...(authorization ? {headers: {Authorization: authorization}} : {}),
      ...(controller ? {signal: controller.signal} : {})});
    if (!response.ok || !response.body?.getReader) return null;
    const reader = response.body.getReader();
    const decoder = new TextDecoder("utf-8", {fatal: true});
    const chunks = [];
    let length = 0;
    while (true) {
      const {done, value} = await reader.read();
      if (done) break;
      length += value.byteLength;
      if (length > limit) {
        await reader.cancel();
        return null;
      }
      chunks.push(decoder.decode(value, {stream: true}));
    }
    chunks.push(decoder.decode());
    return {source: chunks.join(""), base: response.url || url};
  } catch (_) {
    return null;
  } finally {
    clearTimeout(timer);
  }
}

async function readManifest(candidate) {
  const {url, kind} = candidate;
  let bytes;
  try {
    const origin = originFor(url);
    const authenticated = !!origin && await sharesBrowserSession();
    const authorization = authenticated && policy.authorizationOrigins.has(origin)
      ? candidate.context?.authorization : "";
    const limit = CdmMediaManifest.MAX_BYTES;
    let playlist = await loadPlaylist(url, limit, authenticated, authorization, "");
    if (!playlist && !authenticated && dailymotionStream(candidate) &&
        (candidate.masterRedirect || dailymotionMasterUrl(url)) &&
        dailymotionPlayers.has(candidate.publicPlayerOrigin)) {
      const results = await cdmApi.scripting.executeScript({
        target: {tabId: candidate.tabId, frameIds: [candidate.frameId]},
        func: loadPlaylist, args: [url, limit, false, "", candidate.publicPlayerOrigin]
      });
      playlist = results?.[0]?.result;
    }
    if (!playlist || !originFor(playlist.base)) throw new Error("Playlist unavailable");
    bytes = new TextEncoder().encode(playlist.source);
    const references = [];
    const variants = new Map();
    const inspection = CdmMediaManifest.inspect(kind, bytes, references, variants);
    if (inspection.supported && inspection.initialization) {
      const init = inspection.initialization;
      const url = new URL(init.url, playlist.base).href;
      if (originFor(url) && safeValue(url, 2047))
        manifestInitialization.set(candidate, {...init, url});
    }
    if (inspection.supported && variants.size) {
      const urls = new Map();
      for (const [id, reference] of variants) {
        const child = new URL(reference, playlist.base);
        if (originFor(child.href) && safeValue(child.href, 2047)) urls.set(id, child.href);
      }
      renditionUrls.set(candidate, urls);
    }
    if (inspection.supported && references.length) {
      inspection.references = new Set();
      for (const reference of references) {
        try {
          const child = new URL(reference, playlist.base);
          child.hash = "";
          if (originFor(child.href)) inspection.references.add(child.href);
        } catch (_) { /* Ignore unresolvable references. */ }
      }
    }
    return inspection;
  } catch (_) {
    return {supported: false, reason: "Manifest could not be inspected",
      tracks: {video: [], audio: [], subtitle: []}};
  } finally {
    if (bytes) bytes.fill(0);
  }
}

function mediaAllowed(url, pageUrl) {
  return originFor(url) && safeValue(url, 2047) && !CdmFilters.excluded(url, policy.sites) &&
    (!originFor(pageUrl) || !CdmFilters.excluded(pageUrl, policy.sites));
}

// Keep recent offers available when Chromium suspends its service worker.
// Session storage is extension-only and cleared when the browser exits.
const restoredMedia = new WeakSet();
const mediaReady = (async () => {
  const stored = await extensionSessionStorage?.get("mediaCandidates");
  for (const [key, candidate] of stored?.mediaCandidates || []) {
    if (Date.now() - candidate.at <= MEDIA_TTL_MS) {
      const {tracks, supported, reason, ...metadata} = candidate;
      const restored = {...metadata, context: {}};
      restoredMedia.add(restored);
      mediaCandidates.set(key, restored);
    }
  }
})().catch(() => {});
let mediaWrite = Promise.resolve();

function saveMedia() {
  if (!extensionSessionStorage) return;
  mediaWrite = mediaWrite.then(() => {
    const snapshot = [];
    for (const [key, candidate] of mediaCandidates) {
      if (candidate.youtube || Date.now() - candidate.at > MEDIA_TTL_MS) continue;
      const {context, pageUrl, tracks, supported, reason, thumbnailUrl, ...metadata} = candidate;
      snapshot.push([key, {...metadata, pageUrl: originFor(pageUrl) || ""}]);
    }
    return extensionSessionStorage.set({mediaCandidates: snapshot});
  }).catch(() => {});
  return mediaWrite;
}

function mediaFrame(tabId, frameId) {
  let frames = mediaFrames.get(tabId);
  if (!frames) mediaFrames.set(tabId, frames = new Map());
  let frame = frames.get(frameId);
  if (!frame) frames.set(frameId, frame = {});
  return frame;
}

function currentMediaFrame(tabId, frameId, frame) {
  return mediaFrames.get(tabId)?.get(frameId) === frame;
}

function beginMediaRequest(details) {
  if (details.incognito || !Number.isInteger(details.tabId) || details.tabId < 0 ||
      !Number.isInteger(details.frameId) || details.frameId < 0 ||
      typeof details.requestId !== "string" || mediaRequests.has(details.requestId)) return;
  const frame = mediaFrame(details.tabId, details.frameId);
  if (frame.documentId && details.documentId && frame.documentId !== details.documentId) return;
  if (mediaRequests.size >= 2048) mediaRequests.delete(mediaRequests.keys().next().value);
  mediaRequests.set(details.requestId, {
    tabId: details.tabId, frameId: details.frameId, frame, initialUrl: details.url
  });
  // A download may be announced before the asynchronous response observer.
  if (details.method === "GET" && originFor(details.url) && observingRefreshRequests())
    rememberDownloadResponse(details, details.url, "", 0);
}

function endMediaRequest(details) {
  mediaRequests.delete(details.requestId);
}

async function captureMedia(details) {
  if (details.incognito || !Number.isInteger(details.tabId) || details.tabId < 0 ||
      details.method !== "GET" || ![200, 206].includes(details.statusCode) ||
      !originFor(details.url) || !safeValue(details.url, 2047)) return;
  const headers = details.responseHeaders || [];
  const mime = safeValue(headers.find(header =>
    String(header.name || "").toLowerCase() === "content-type")?.value || "", 127);
  const filename = CdmMediaManifest.responseFilename(details.url, headers);
  const kind = CdmFilters.mediaKind(details.url, mime, filename,
    details.type === "media" ? "video" : "");
  if (!kind) return;
  const frameId = Number.isInteger(details.frameId) && details.frameId >= 0 ? details.frameId : 0;
  const request = typeof details.requestId === "string"
    ? mediaRequests.get(details.requestId) : null;
  if (typeof details.requestId === "string" &&
      (!request || request.tabId !== details.tabId || request.frameId !== frameId)) return;
  const frame = request?.frame || mediaFrame(details.tabId, frameId);
  const current = () => currentMediaFrame(details.tabId, frameId, frame) &&
    (!frame.documentId || !details.documentId || frame.documentId === details.documentId);
  if (!current()) return;
  const pageUrl = details.documentUrl || details.originUrl || details.initiator || "";
  const publicPlayerOrigin = [details.documentUrl, details.originUrl, details.initiator]
    .map(originFor).find(origin => dailymotionPlayers.has(origin));
  const url = new URL(details.url);
  url.hash = "";
  const key = JSON.stringify([details.tabId, frameId, url.href]);
  await Promise.all([policyReady, mediaReady]);
  if (!current() || !mediaAllowed(details.url, pageUrl)) return;
  pruneMedia();
  const hasManifest = [...mediaCandidates.values()].some(value =>
    value.tabId === details.tabId && value.frameId === frameId &&
    ["hls", "dash"].includes(value.kind));
  if (CdmFilters.playbackFragment(details.url, kind, details.statusCode, headers,
      hasManifest && details.type !== "media")) return;
  const existing = mediaCandidates.get(key);
  const redirect = dailymotionRedirects.get(details.requestId);
  const masterRedirect = kind === "hls" && redirect?.tabId === details.tabId &&
    redirect.frameId === details.frameId && Date.now() - redirect.at < 30000;
  if (redirect) dailymotionRedirects.delete(details.requestId);
  if (existing && masterRedirect) existing.masterRedirect = true;
  const totalBytes = CdmFilters.mediaSize(kind, details.statusCode, headers);
  if (existing && existing.mime === mime && existing.kind === kind &&
      (!totalBytes || existing.totalBytes === totalBytes)) {
    existing.at = Date.now();
    return;
  }
  if (mediaInflight.has(key)) return;
  const capture = {tabId: details.tabId, frameId};
  mediaInflight.set(key, capture);
  try {
    const context = await offerContext(
      {referrer: details.documentUrl || "", mediaScoped: true, mediaRequest: request,
        requestId: details.requestId, cookieStoreId: details.cookieStoreId}, details.url);
    if (!current() || mediaInflight.get(key) !== capture || !mediaAllowed(details.url, pageUrl)) return;
    if (mediaCandidates.size >= MEDIA_MAX && !existing) {
      const direct = [...mediaCandidates].find(([, entry]) =>
        ["video", "audio"].includes(entry.kind) && !entry.youtube);
      if (!direct && ["video", "audio"].includes(kind)) return;
      mediaCandidates.delete(direct ? direct[0] : mediaCandidates.keys().next().value);
    }
    mediaCandidates.set(key, {id: existing?.id || requestId(), url: url.href, kind, mime,
      totalBytes, filename, tabId: details.tabId, frameId, context, pageUrl,
      cookieStoreId: details.cookieStoreId,
      publicPlayerOrigin, masterRedirect: masterRedirect || existing?.masterRedirect, at: Date.now()});
    await saveMedia();
  } finally {
    if (mediaInflight.get(key) === capture) mediaInflight.delete(key);
  }
}

function rememberDownloadResponse(details, url, filename, totalBytes) {
  const key = downloadResponseKey(details.cookieStoreId, url);
  const previous = responseFilenames.get(key);
  const recent = previous && Date.now() - previous.at < HEADER_WINDOW_MS;
  const ambiguous = recent && (previous.ambiguous || previous.tabId !== details.tabId);
  responseFilenames.set(key, {filename, totalBytes, tabId: details.tabId, finalUrl: details.url,
    ambiguous, at: Date.now()});
  if (responseFilenames.size > 128)
    responseFilenames.delete(responseFilenames.keys().next().value);
}

function observeMediaHeaders(details) {
  if (!details.incognito && details.method === "GET" &&
      [200, 206].includes(details.statusCode) && originFor(details.url) &&
      safeValue(details.url, 2047)) {
    const filename = CdmMediaManifest.contentDispositionFilename(details.responseHeaders);
    if (filename || observingRefreshRequests()) {
      // A partial response's Content-Length counts only that range.
      const length = details.statusCode === 200 && details.responseHeaders.find(
        header => header.name.toLowerCase() === "content-length")?.value;
      const bytes = Number(length);
      const totalBytes = Number.isSafeInteger(bytes) && bytes > 0 ? bytes : 0;
      rememberDownloadResponse(details, details.url, filename, totalBytes);
      const initial = mediaRequests.get(details.requestId)?.initialUrl;
      if (initial && initial !== details.url &&
          (restoringRefreshTabs || refreshPrefix(details.tabId)))
        rememberDownloadResponse(details, initial, filename, totalBytes);
    } else {
      responseFilenames.delete(downloadResponseKey(details.cookieStoreId, details.url));
    }
  }
  return captureMedia(details).catch(() => {});
}

const manifestInspections = new WeakMap();
const manifestInitialization = new WeakMap();
const manifestReferences = new WeakMap();
const renditionUrls = new WeakMap();

async function inspectMedia(candidate) {
  if (!["hls", "dash"].includes(candidate.kind) || candidate.tracks) return;
  let pending = manifestInspections.get(candidate);
  if (!pending || pending.retryAt <= Date.now()) {
    pending = {retryAt: Infinity};
    manifestInspections.set(candidate, pending);
    pending.task = readManifest(candidate).then(inspection => {
      if (inspection.kind) {
        candidate.tracks = inspection.tracks;
        candidate.tracks.video.sort((a, b) => b.height - a.height ||
          b.width - a.width || b.bandwidth - a.bandwidth);
        const seen = new Set();
        candidate.tracks.video = candidate.tracks.video.filter(track => {
          if (seen.has(track.quality)) return false;
          seen.add(track.quality);
          return true;
        });
        candidate.supported = inspection.supported;
        candidate.reason = inspection.reason;
        if (inspection.references) manifestReferences.set(candidate, inspection.references);
      } else {
        pending.retryAt = Date.now() + 15000;
      }
    });
  }
  await pending.task;
}

let headerObserverRegistered = false;
let mediaObserverRegistered = false;
let mediaRequestsRegistered = false;
let youtubeObserverRegistered = false;

function registerRequestObservers() {
  const webRequest = cdmApi.webRequest;
  if (!webRequest) return;
  if (!headerObserverRegistered && webRequest.onSendHeaders) {
    const options = ["requestHeaders", "extraHeaders"];
    try {
      webRequest.onSendHeaders.addListener(observeSendHeaders,
        {urls: ["http://*/*", "https://*/*"]}, options);
      headerObserverRegistered = true;
    } catch (_) {
      // Some Firefox 109 builds reject extraHeaders. Retry explicitly instead
      // of silently losing all request observation; sensitive fields still use
      // the same allowlist and per-origin consent checks.
      if (CDM_BROWSER !== "firefox") return;
      try {
        webRequest.onSendHeaders.addListener(observeSendHeaders,
          {urls: ["http://*/*", "https://*/*"]}, ["requestHeaders"]);
        headerObserverRegistered = true;
        cdmLog.warn("extraHeaders unavailable; using Firefox requestHeaders fallback");
      } catch (_) { /* Retry if the browser enables access. */ }
    }
  }
  if (!mediaRequestsRegistered && webRequest.onBeforeRequest) {
    const urls = {urls: ["http://*/*", "https://*/*"]};
    try {
      webRequest.onBeforeRequest.addListener(beginMediaRequest, urls);
      webRequest.onCompleted?.addListener(endMediaRequest, urls);
      webRequest.onErrorOccurred?.addListener(endMediaRequest, urls);
      mediaRequestsRegistered = true;
    } catch (_) { /* Retry if the browser enables access. */ }
  }
  if (!mediaObserverRegistered && webRequest.onHeadersReceived) {
    try {
      webRequest.onHeadersReceived.addListener(observeMediaHeaders,
        {urls: ["http://*/*", "https://*/*"]}, ["responseHeaders"]);
      mediaObserverRegistered = true;
      webRequest.onBeforeRedirect?.addListener(observeMediaRedirect,
        {urls: ["https://*.dailymotion.com/cdn/manifest/video/*", "https://drive.google.com/*"]});
    } catch (_) { /* Retry if the browser enables access. */ }
  }
  if (!youtubeObserverRegistered && webRequest.onBeforeRequest) {
    try {
      webRequest.onBeforeRequest.addListener(observeYouTubePlayback,
        {urls: ["https://*.googlevideo.com/videoplayback*"]}, ["requestBody"]);
      youtubeObserverRegistered = true;
    } catch (_) { /* Retry if the browser enables access. */ }
  }
}
registerRequestObservers();
cdmApi.permissions?.onAdded?.addListener(() => {
  registerRequestObservers();
  void refreshSessionSharing();
});
cdmApi.permissions?.onRemoved?.addListener(change => {
  clearSessionContext();
  driveRedirects.clear();
  responseFilenames.clear();
  void refreshSessionSharing();
  if (change.origins?.length || change.permissions?.includes("webRequest")) {
    mediaRequests.clear();
    mediaFrames.clear();
    mediaInflight.clear();
    clearAllYouTube();
    void mediaReady.then(() => { mediaCandidates.clear(); return saveMedia(); });
  }
});

function discoverYouTubeFormats(sender) {
  const videoId = youtubeVideoIdFromPage(sender.url);
  if (!videoId) return Promise.resolve(null);
  const key = JSON.stringify([sender.tab.id, sender.frameId, videoId]);
  const previous = youtubeProbes.get(key);
  if (previous && Date.now() < previous.expiresAt) return previous.task;

  // Coalesce concurrent popup requests for the same player.
  // An empty result can be retried as soon as the player becomes ready.
  const entry = {tabId: sender.tab.id, frameId: sender.frameId, expiresAt: Infinity};
  entry.task = probeYouTube(sender).catch(() => null).then(found => {
    if (youtubeProbes.get(key) !== entry) return null;
    if (found?.videoId !== videoId || !found.formats.length) {
      youtubeProbes.delete(key);
      return null;
    }
    entry.expiresAt = Date.now() + 5000;
    return found;
  });
  if (youtubeProbes.size >= MEDIA_MAX && !previous)
    youtubeProbes.delete(youtubeProbes.keys().next().value);
  youtubeProbes.set(key, entry);
  return entry.task;
}

async function listYouTube(sender, refresh = false) {
  const found = await discoverYouTubeFormats(sender);
  if (!found) return [];
  for (const [key, value] of mediaCandidates) {
    if (value.youtube && value.tabId === sender.tab.id && value.frameId === sender.frameId &&
        value.youtube.videoId !== found.videoId) mediaCandidates.delete(key);
  }
  let rows = [];
  for (const format of found.formats) {
    const session = format.adaptive === true ? youtubeSession(sender, found.videoId) : null;
    const refreshRequired = format.adaptive === true && !CdmYouTubeSabrCapture.select(session,
      format.itag, format);
    const filename = youtubeFilename(found.title, format.quality);
    const key = `youtube\n${sender.tab.id}\n${sender.frameId}\n${found.videoId}\n${format.itag}`;
    if (!mediaCandidates.has(key) && mediaCandidates.size >= MEDIA_MAX)
      mediaCandidates.delete(mediaCandidates.keys().next().value);
    const id = mediaCandidates.get(key)?.id || requestId();
    mediaCandidates.set(key, {id, url: format.url, kind: "video", mime: format.mime, filename,
      totalBytes: format.totalBytes, quality: format.quality, tabId: sender.tab.id,
      frameId: sender.frameId, context: {}, pageReferrer: sender.url,
      youtube: {videoId: found.videoId, itag: format.itag, adaptive: format.adaptive === true},
      youtubeItag: format.adaptive === true ? format.itag : 0, refreshRequired,
      supported: true, reason: refreshRequired ? "Fresh playback authorization is required" : "",
      at: Date.now()});
    rows.push({id, kind: "video", filename, quality: format.quality, totalBytes: format.totalBytes,
      refreshRequired, supported: true, reason: refreshRequired ? "Refresh required" : ""});
  }
  if (refresh && rows.some(row => row.refreshRequired)) {
    const refreshed = await refreshYouTubeSession(sender, found.videoId);
    if (refreshed) return listYouTube(sender, false);
    rows = rows.map(row => ({...row, refreshRequired: row.refreshRequired,
      reason: row.refreshRequired ? "Keep the video playing and refresh again" : row.reason}));
  }
  return rows;
}

async function offerCandidate(candidate, sender, selectionInput) {
  if (!candidate || candidate.supported === false) return {ok: false, unsupported: true};
  const frame = mediaFrame(candidate.tabId, candidate.frameId);
  const current = () => currentMediaFrame(candidate.tabId, candidate.frameId, frame);
  let selection = null;
  if (["hls", "dash"].includes(candidate.kind)) {
    if (selectionInput?.video && !candidate.tracks) await inspectMedia(candidate);
    selection = CdmMediaManifest.validSelection(candidate, selectionInput);
    if (!selection) return {ok: false};
  }
  const urls = renditionUrls.get(candidate);
  const track = candidate.tracks?.video.find(track => track.id === selection?.video);
  const audioTracks = candidate.tracks?.audio.filter(audio => audio.group === track?.audioGroup) || [];
  const audio = audioTracks.find(audio => audio.isDefault) || audioTracks[0];
  const rendition = !selection?.audio && !selection?.subtitle && urls?.get(selection?.video);
  if (rendition) {
    const sameOrigin = originFor(rendition) === originFor(candidate.url);
    candidate = {...candidate, url: rendition, context: sameOrigin ? candidate.context : {}};
    selection = null;
  }
  let audioUrl = rendition ? urls.get(audio?.id) : undefined;
  if (rendition && audio && !audioUrl) return {ok: false, reason: "Audio playlist unavailable"};
  const dmTrack = dailymotionTrack(candidate);
  if (!audioUrl && dmTrack?.[2] === "h264") {
    const companion = [...mediaCandidates.values()].filter(other => {
      if (other.tabId !== candidate.tabId || other.frameId !== candidate.frameId) return false;
      const parts = dailymotionTrack(other);
      return parts?.[1] === dmTrack[1] && parts[2] === "aac";
    }).sort((a, b) => b.at - a.at)[0];
    audioUrl = companion?.url;
    if (!audioUrl) return {ok: false, reason: "Waiting for the audio stream"};
  }
  if (audioUrl && (!mediaAllowed(audioUrl, candidate.pageUrl) ||
      !await cdmApi.permissions.contains({permissions: ["webRequest"],
        origins: [originFor(audioUrl) + "/*"]}).catch(() => false))) return {ok: false};
  const origin = originFor(candidate.url);
  const allowed = origin && await cdmApi.permissions.contains({permissions: ["webRequest"],
    origins: [`${origin}/*`]}).catch(() => false);
  if (!allowed || !mediaAllowed(candidate.url, candidate.pageUrl))
    return {ok: false, reason: "media permission"};
  let media = {...candidate, audioUrl, pageUrl: candidate.pageUrl || sender.url};
  const init = manifestInitialization.get(candidate);
  if (init) manifestInitialization.set(media, init);
  const inspectedUrls = renditionUrls.get(candidate);
  if (inspectedUrls) renditionUrls.set(media, inspectedUrls);
  if (["hls", "dash"].includes(candidate.kind)) {
    if (dailymotionStream(candidate)) media.playbackReferrer = playerOrigin(candidate) + "/";
    const pageTitle = safeValue(sender.tab?.title, 384).replace(/[\\/]/g, "-");
    const title = candidate.title || CdmMediaManifest.cleanFilename(pageTitle) || (dailymotionStream(candidate) ? "Dailymotion video" : "Video");
    media.title = title;
    media.filename = title + (candidate.kind === "hls" ? ".m3u8" : ".mpd");
  }
  if (candidate.youtube) {
    let valid = await validateCurrentYouTube(sender, candidate.youtube.videoId);
    if (!valid) return {ok: false, reason: "current video"};
    let format = valid.found.formats.find(item => item.itag === candidate.youtube.itag &&
      (item.adaptive === true) === candidate.youtube.adaptive);
    if (!format) return {ok: false, reason: "format"};
    if (format.adaptive === true && !CdmYouTubeSabrCapture.select(
        youtubeSession(sender, candidate.youtube.videoId), format.itag, format)) {
      const refreshed = await refreshYouTubeSession(valid.sender, candidate.youtube.videoId);
      if (!refreshed) return {ok: false, refreshRequired: true};
      valid = await validateCurrentYouTube(valid.sender, candidate.youtube.videoId);
      format = valid?.found.formats.find(item => item.itag === candidate.youtube.itag &&
        item.adaptive === true);
      if (!format) return {ok: false, refreshRequired: true};
    }
    candidate.url = format.url;
    const directEstimate = Number.isSafeInteger(format.estimatedBytes) && format.estimatedBytes > 0
      ? format.estimatedBytes : 0;
    candidate.totalBytes = format.totalBytes || directEstimate;
    candidate.youtubeItag = format.adaptive === true ? format.itag : 0;
    let sabrSelection = null, youtubeHeight = 0, youtubeContext = null;
    if (format.adaptive === true) {
      const capture = youtubeSessionEntry(sender, candidate.youtube.videoId);
      sabrSelection = CdmYouTubeSabrCapture.select(
        capture?.session, format.itag, format);
      youtubeHeight = parseInt(format.quality, 10);
      if (!sabrSelection || !Number.isInteger(youtubeHeight) || youtubeHeight < 1 || youtubeHeight > 4320)
        return {ok: false, refreshRequired: true};
      youtubeContext = {sender: valid.sender, videoId: candidate.youtube.videoId, format,
        generation: capture.generation, current};
      const audioBytes = valid.found.audioSizes.get(sabrSelection.audioItag);
      const videoBytes = Number.isSafeInteger(format.videoBytes) && format.videoBytes > 0
        ? format.videoBytes : 0;
      const combined = videoBytes && audioBytes ? videoBytes + audioBytes : 0;
      candidate.totalBytes = Number.isSafeInteger(combined) ? combined : 0;
    }
    media = {...candidate, youtubeSession: sabrSelection, youtubeHeight, youtubeContext,
      title: valid.found.title, author: valid.found.author,
      thumbnailUrl: valid.found.thumbnailUrl, duration: valid.found.duration};
  }
  if (!current()) return {ok: false, reason: "navigation"};
  const ok = await offerDownload(media, candidate.url, {media, selection, current});
  return {ok, ...(ok ? {} : {reason: "native offer"}),
    ...(candidate.refreshRequired ? {refreshRequired: !ok} : {})};
}

async function activeTab() {
  const tabs = await cdmApi.tabs?.query?.({active: true, currentWindow: true}) || [];
  return tabs[0] || null;
}

async function listMedia(tabId) {
  const candidates = [...mediaCandidates.values()].filter(value => !value.youtube &&
    value.tabId === tabId &&
    mediaAllowed(value.url, value.pageUrl));
  await Promise.all(candidates.map(inspectMedia));
  pruneMedia();
  const visible = candidates.filter(value => mediaCandidates.get(
    JSON.stringify([value.tabId, value.frameId, value.url])) === value &&
    !candidates.some(master => master !== value && master.tabId === value.tabId &&
      master.frameId === value.frameId && manifestReferences.get(master)?.has(value.url)));
  const players = new Map();
  const result = [];
  for (const candidate of visible) {
    if (!dailymotionStream(candidate)) {
      result.push(candidate);
      continue;
    }
    if (dailymotionTrack(candidate)?.[2] === "aac") continue;
    const key = JSON.stringify([candidate.tabId, candidate.frameId]);
    const previous = players.get(key);
    const rank = dailymotionPlaylistRank(candidate);
    const previousRank = previous ? dailymotionPlaylistRank(previous) : -2;
    if (rank > previousRank || (rank === previousRank && candidate.at >= previous.at))
      players.set(key, candidate);
  }
  const rows = result.map(publicMedia);
  for (const player of players.values()) {
    const row = publicMedia(player);
    const asset = dailymotionTrack(player)?.[1];
    if (asset && !row.tracks.video.length) {
      const hasAudio = candidates.some(candidate => {
        if (candidate.tabId !== player.tabId || candidate.frameId !== player.frameId ||
            candidate.supported === false) return false;
        const track = dailymotionTrack(candidate);
        return track?.[1] === asset && track[2] === "aac";
      });
      if (!hasAudio) {
        row.supported = false;
        row.reason = "Waiting for the player to load the audio stream.";
      }
    }
    rows.push(row);
  }
  return rows;
}

async function popupMedia(refresh = false) {
  const tab = await activeTab();
  if (!tab?.id || tab.incognito || !originFor(tab.url)) return [];
  const [youtube, otherMedia] = await Promise.all([
    CdmYouTubeProbe.isYouTubePage(tab.url)
      ? listYouTube({tab, frameId: 0, url: tab.url}, refresh) : [],
    listMedia(tab.id)
  ]);
  return [...youtube.map(row => ({...row, youtube: true, tabId: tab.id, frameId: 0})),
    ...otherMedia].slice(0, MEDIA_MAX);
}

async function popupSite() {
  const tab = await activeTab(), origin = originFor(tab?.url || "");
  return {origin: origin || "", mode: origin ? siteMode(origin) : "ask",
    authorization: !!origin && policy.authorizationOrigins.has(origin)};
}

function storageSet(value) {
  return cdmApi.storage.sync.set(value);
}

cdmApi.runtime.onMessage.addListener((message, sender, reply) => {
  if (sender.url !== cdmApi.runtime.getURL("popup.html") ||
      !String(message?.type || "").startsWith("cdm_popup_")) return;
  (async () => {
    await Promise.all([policyReady, mediaReady]);
    pruneMedia();
    if (message.type === "cdm_popup_site") { reply(await popupSite()); return; }
    if (message.type === "cdm_popup_media") { reply(await popupMedia(message.refresh === true)); return; }
    if (message.type === "cdm_popup_set_site_mode") {
      const tab = await activeTab(), origin = originFor(tab?.url || "");
      if (!origin || !["ask", "always", "never"].includes(message.mode)) { reply({ok: false}); return; }
      const modes = {...policy.modes, [origin]: message.mode};
      await storageSet({siteModes: modes});
      policy.modes = normalizeSiteModes(modes);
      reply({ok: true});
      return;
    }
    if (message.type === "cdm_popup_set_authorization") {
      const tab = await activeTab(), origin = originFor(tab?.url || "");
      if (!origin) { reply({ok: false}); return; }
      const origins = new Set(policy.authorizationOrigins);
      if (message.enabled === true) origins.add(origin);
      else origins.delete(origin);
      const values = [...origins];
      await storageSet({authorizationOrigins: values});
      policy.authorizationOrigins = new Set(values);
      purgeRevokedAuthorization();
      reply({ok: true});
      return;
    }
    if (message.type === "cdm_popup_media_offer") {
      const tab = await activeTab();
      const candidate = [...mediaCandidates.values()].find(value => value.id === message.id &&
        value.tabId === tab?.id && value.frameId === message.frameId);
      if (!candidate || !tab || tab.incognito) { reply({ok: false}); return; }
      reply(await offerCandidate(candidate, {tab, frameId: candidate.frameId, url: tab.url},
        message.selection));
      return;
    }
    reply({ok: false});
  })().catch(() => reply(message.type === "cdm_popup_media" ? [] : {ok: false}));
  return true;
});

cdmApi.storage.onChanged.addListener((changes, area) => {
  if (area !== "sync") return;
  try {
    if (changes.interceptionFilters)
      policy.filters = CdmFilters.normalize(changes.interceptionFilters.newValue);
    if (changes.siteExclusions)
      policy.sites = CdmFilters.normalizeSites(changes.siteExclusions.newValue);
    if (changes.siteModes) policy.modes = normalizeSiteModes(changes.siteModes.newValue);
    if (changes.authorizationOrigins) {
      policy.authorizationOrigins = new Set(normalizeOrigins(changes.authorizationOrigins.newValue || []));
      purgeRevokedAuthorization();
    }
    policy.valid = true;
  } catch (_) { policy.valid = false; }
});

function clearMediaFrame(tabId, frameId) {
  const matches = value => value.tabId === tabId &&
    (frameId === undefined || value.frameId === frameId);
  if (frameId === undefined) mediaFrames.delete(tabId);
  else mediaFrames.get(tabId)?.delete(frameId);
  for (const [key, session] of youtubeSessions) {
    if (matches(session)) clearYouTubeFrame(key);
  }
  for (const waiter of youtubeWaiters.values()) {
    if (matches({tabId: waiter.sender.tab.id, frameId: waiter.sender.frameId}))
      waiter.finish(false);
  }
  for (const [key, probe] of youtubeProbes) {
    if (matches(probe)) youtubeProbes.delete(key);
  }
  for (const [key, value] of mediaInflight) {
    if (matches(value)) mediaInflight.delete(key);
  }
  function removeCandidates(restoredOnly = false) {
    let changed = false;
    for (const [key, value] of mediaCandidates) {
      if (matches(value) && (!restoredOnly || restoredMedia.has(value)))
        changed = mediaCandidates.delete(key) || changed;
    }
    return changed;
  }
  const changed = removeCandidates();
  void mediaReady.then(() => {
    if (removeCandidates(true) || changed) return saveMedia();
  });
}

function navigateMediaFrame(details) {
  trackRefreshPage(details);
  clearMediaFrame(details.tabId, details.frameId === 0 ? undefined : details.frameId);
  Object.assign(mediaFrame(details.tabId, details.frameId),
    {documentId: details.documentId, url: details.url});
}

cdmApi.webNavigation?.onCommitted?.addListener(navigateMediaFrame);
cdmApi.webNavigation?.onHistoryStateUpdated?.addListener(navigateMediaFrame);
cdmApi.webNavigation?.onReferenceFragmentUpdated?.addListener(navigateMediaFrame);
cdmApi.tabs?.onRemoved?.addListener(tabId => {
  void refreshReady.then(() => {
    if (refreshTabs.delete(tabId)) saveRefreshTabs();
  });
  clearMediaFrame(tabId);
});
cdmApi.tabs?.onUpdated?.addListener((tabId, change) => {
  if (change.url)
    trackRefreshPage({tabId, frameId: 0, url: change.url});
  if (!cdmApi.webNavigation?.onCommitted && (change.url || change.status === "loading"))
    clearMediaFrame(tabId);
});
