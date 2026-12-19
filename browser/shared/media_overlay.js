// This document owns its player overlay and reports playable HTTP(S) sources.
(() => {
  const api = typeof browser !== "undefined" ? browser : chrome;
  if (api.extension?.inIncognitoContext) return;
  if (globalThis.__cdmMediaOverlay) {
    globalThis.__cdmMediaOverlay.refresh();
    return;
  }
  let host, button, panel, title, rows = [];
  let singleChoice;
  const downloadLabel = () => onYouTube() ? "Download with cdm" : "Download this video";
  let refreshing = false, rendered = "", reportedSources = "";
  let youtubePage = null, youtubeLoading = false, youtubePending = null;
  let nextYouTubeProbe = 0;

  function onYouTube() {
    try {
      const page = new URL(location.href);
      return ["www.youtube.com", "m.youtube.com", "www.youtube-nocookie.com"]
        .includes(page.hostname) &&
        (page.pathname === "/watch" || page.pathname.startsWith("/embed/"));
    } catch (_) { return false; }
  }

  function formatSize(bytes) {
    if (!Number.isSafeInteger(bytes) || bytes <= 0) return "size unknown";
    if (bytes >= 1048576) return `${(bytes / 1048576).toFixed(1)} MB`;
    return `${(bytes / 1024).toFixed(1)} KB`;
  }

  function playingVideo() {
    let chosen = null, area = 0;
    for (const video of document.querySelectorAll("video")) {
      if (video.paused || video.ended) continue;
      const rect = video.getBoundingClientRect();
      const size = rect.width * rect.height;
      if (rect.width >= 160 && rect.height >= 90 && rect.bottom > 0 &&
          rect.top < (window.innerHeight || 100000) && size > area) {
        chosen = video;
        area = size;
      }
    }
    return chosen;
  }

  function ensureUi() {
    if (host) {
      if (host.isConnected === false) document.documentElement.appendChild(host);
      return;
    }
    host = document.createElement("div");
    host.style.position = "fixed";
    host.style.pointerEvents = "none";
    host.style.zIndex = "2147483647";
    const shadow = host.attachShadow({mode: "closed"});
    const style = document.createElement("style");
    style.textContent = "button{pointer-events:auto;font:13px sans-serif;cursor:pointer;border:0;border-radius:5px;padding:8px 10px;background:#2276a5;color:#fff;box-shadow:0 2px 8px #0008;max-width:100%}" +
      "button:hover,button:focus{background:#155980}" +
      ".panel{pointer-events:auto;box-sizing:border-box;width:100%;max-height:260px;overflow:auto;margin-top:4px;padding:8px;background:#20262c;color:#fff;border-radius:5px;box-shadow:0 2px 12px #0009;font:13px sans-serif}" +
      ".panel[hidden]{display:none}.title{overflow-wrap:anywhere;margin:0 0 6px}" +
      ".panel select{box-sizing:border-box;width:100%;margin:3px 0;padding:6px;background:#111722;color:#fff;border:1px solid #657485;border-radius:4px;font:12px sans-serif}" +
      ".panel button{display:block;width:100%;margin:3px 0;text-align:left;overflow-wrap:anywhere}" +
      "button:first-of-type{display:block;margin-left:auto}";
    button = document.createElement("button");
    button.type = "button";
    button.textContent = downloadLabel();
    button.addEventListener("click", async () => {
      if (!onYouTube() && singleChoice) {
        singleChoice.click();
        return;
      }
      const opening = panel.hidden;
      panel.hidden = !panel.hidden;
      if (!opening) return;
      button.textContent = downloadLabel();
      if (onYouTube()) {
        if (youtubePage !== location.href || !rows.length) await discoverYouTube();
      } else await refresh();
    });
    panel = document.createElement("div");
    panel.className = "panel";
    panel.hidden = true;
    title = document.createElement("p");
    title.className = "title";
    shadow.append(style, button, panel);
    document.documentElement.appendChild(host);
    render();
  }

  async function discoverYouTube() {
    const page = location.href;
    if (youtubePending?.page === page) return youtubePending.task;
    if (youtubePage !== page) rows = [];
    youtubePage = page;
    youtubeLoading = true;
    if (!rows.length) render();
    const pending = {page};
    youtubePending = pending;
    pending.task = (async () => {
      try {
        const found = await api.runtime.sendMessage({type: "cdm_youtube_formats_tab", pageUrl: page});
        if (youtubePending !== pending || location.href !== page) return;
        const next = Array.isArray(found) ? found.filter(item =>
          typeof item.id === "string" && item.id.length <= 128 &&
          item.kind === "video" && typeof item.filename === "string" &&
          item.filename.length <= 511 && typeof item.quality === "string" &&
          item.quality.length <= 32 && Number.isSafeInteger(item.totalBytes) &&
          item.totalBytes >= 0).slice(0, 16) : [];
        const changed = JSON.stringify(next) !== JSON.stringify(rows);
        rows = next;
        if (changed || !rows.length) render();
      } catch (_) {
        if (youtubePending === pending && location.href === page) { rows = []; render(); }
      } finally {
        if (youtubePending === pending) {
          youtubeLoading = false;
          youtubePending = null;
          nextYouTubeProbe = location.href === page
            ? Date.now() + (rows.length ? 5000 : 500) : 0;
          if (location.href === page && !rows.length) render();
        }
      }
    })();
    return pending.task;
  }

  function position() {
    if (!host) return;
    const video = playingVideo();
    if (!video || (!onYouTube() && !rows.length)) {
      host.style.display = "none";
      panel.hidden = true;
      return;
    }
    const rect = video.getBoundingClientRect();
    const viewportWidth = window.innerWidth || rect.right;
    host.style.right = `${Math.max(8, viewportWidth - Math.min(rect.right - 8, viewportWidth - 8))}px`;
    host.style.width = `${Math.min(296, Math.max(140, rect.width - 16), viewportWidth - 16)}px`;
    host.style.top = `${Math.max(0, rect.top + 8)}px`;
    host.style.display = "block";
  }

  function mediaTitle() {
    const titles = [globalThis.navigator?.mediaSession?.metadata?.title,
      document.querySelector?.('meta[property="og:title"]')?.content,
      document.querySelector?.('a[href*="dailymotion.com/video/"], a[href^="/video/"]')?.textContent,
      document.title];
    return titles.map(value => value?.trim()).find(value =>
      value && !/^dailymotion(?: (?:video )?player)?$/i.test(value)) || document.title;
  }

  function render() {
    const pageTitle = (onYouTube() ? document.title : rows[0]?.title || mediaTitle()) || "Video";
    title.textContent = (onYouTube()
      ? pageTitle.replace(/^\(\d+\)\s*/, "").replace(/\s+-\s+YouTube$/, "")
      : pageTitle).slice(0, 120);
    panel.replaceChildren(title);
    const choices = [];
    for (const item of rows) {
      const streaming = item.kind === "hls" || item.kind === "dash";
      if (item.supported === false) {
        const note = document.createElement("p");
        note.textContent = item.reason || "This stream is unsupported.";
        panel.appendChild(note);
        continue;
      }
      const tracks = item.tracks?.video || [];
      for (const track of tracks.length ? tracks : [{id: ""}]) {
        const quality = track.quality || item.quality;
        const choice = document.createElement("button");
        choice.type = "button";
        if (onYouTube()) {
          choice.textContent = `${item.quality} · ${formatSize(item.totalBytes)} · ${item.filename}`;
        } else {
          const detail = [quality === "Video" ? "" : quality, item.totalBytes > 0 ? formatSize(item.totalBytes) : ""]
            .filter(Boolean).join(" · ");
          const name = streaming ? item.title || title.textContent : item.filename;
          choice.textContent = [rows.length > 1 ? name : "", detail || "Original quality"]
            .filter(Boolean).join(" · ");
        }
        choices.push(choice);
        choice.addEventListener("click", async () => {
          choice.disabled = true;
          try {
            const result = await api.runtime.sendMessage({type: "cdm_media_offer_tab",
              id: track.candidateId || item.id, ...(track.id ? {selection: {video: track.id}} : {})});
            button.textContent = result?.ok ? "Offered to cdm" : result?.refreshRequired
              ? "Keep the video playing and retry" : "Could not offer media";
            if (result?.ok) panel.hidden = true;
          } catch (_) {
            button.textContent = "Could not offer media";
          } finally { choice.disabled = false; }
        });
        panel.appendChild(choice);
      }
    }
    singleChoice = choices.length === 1 ? choices[0] : null;
    if (!rows.length) {
      const unavailable = document.createElement("p");
      unavailable.textContent = youtubeLoading ? "Checking YouTube formats…" :
        youtubePage ? "Waiting for playback information… Keep the video playing; this list updates automatically." :
        "No downloadable video detected yet.";
      panel.appendChild(unavailable);
    }
  }

  function playerSources() {
    const sources = new Map();
    for (const media of document.querySelectorAll("video, audio")) {
      if (!(media.readyState >= 1) || !/^https?:\/\//i.test(media.currentSrc)) continue;
      sources.set(media.currentSrc, {url: media.currentSrc,
        kind: media.localName === "audio" ? "audio" : "video", height: media.videoHeight || 0,
        duration: Number.isFinite(media.duration) ? media.duration : 0, thumbnailUrl: media.poster || ""});
      if (sources.size >= 8) break;
    }
    return [...sources.values()];
  }

  async function refresh() {
    const playing = playingVideo();
    if (!playing) {
      if (host) host.style.display = "none";
      if (panel) panel.hidden = true;
    } else {
      ensureUi();
      position();
    }
    if (youtubePage && (!onYouTube() || location.href !== youtubePage)) {
      youtubePage = null;
      youtubePending = null;
      youtubeLoading = false;
      panel.hidden = true;
      rows = [];
      nextYouTubeProbe = 0;
    }
    if (onYouTube()) {
      if (playing && Date.now() >= nextYouTubeProbe) await discoverYouTube();
      return;
    }
    if (refreshing) return;
    const sources = playerSources();
    const page = location.href;
    const sourceSignature = JSON.stringify([page, sources]);
    if (!playing && (sourceSignature === reportedSources || !sources.length)) return;
    refreshing = true;
    try {
      const found = await api.runtime.sendMessage({type: "cdm_media_list_tab", pageUrl: page,
        sources: sourceSignature === reportedSources ? [] : sources,
        title: mediaTitle(), height: playing?.videoHeight || 0,
        inspect: !!playing});
      if (!Array.isArray(found) || location.href !== page) return;
      reportedSources = sourceSignature;
      if (!playing || onYouTube()) return;
      rows = found.filter(item =>
        typeof item.id === "string" && item.id.length <= 128 &&
        item.supported !== false && ["hls", "dash", "video"].includes(item.kind) &&
        typeof item.filename === "string" && item.filename.length <= 511).slice(0, 64);
      const signature = JSON.stringify([document.title, rows]);
      if (signature !== rendered) {
        button.textContent = downloadLabel();
        render();
        rendered = signature;
      }
      position();
    } catch (_) {
      if (!playing || onYouTube()) return;
      rows = [];
      rendered = "";
      render();
      button.textContent = downloadLabel();
      position();
    } finally { refreshing = false; }
  }

  globalThis.__cdmMediaOverlay = {refresh};
  document.addEventListener("loadedmetadata", refresh, true);
  document.addEventListener("play", refresh, true);
  document.addEventListener("playing", refresh, true);
  document.addEventListener("yt-navigate-finish", refresh, true);
  document.addEventListener("pause", refresh, true);
  document.addEventListener("ended", refresh, true);
  window.addEventListener("scroll", position, true);
  window.addEventListener("resize", position);
  setInterval(refresh, onYouTube() ? 750 : 2000);
  refresh();
})();
