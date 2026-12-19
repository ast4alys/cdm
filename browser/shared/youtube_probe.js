// Serialized into the page's MAIN world while a permitted YouTube video is playing.
// Return direct MP4 or advertised MP4 adaptive tracks; never eval player source.
globalThis.CdmYouTubeProbe = {
  isYouTubePage(url) {
    try {
      const page = new URL(url);
      return page.protocol === "https:" &&
        ["www.youtube.com", "m.youtube.com", "www.youtube-nocookie.com"]
          .includes(page.hostname) &&
        (page.pathname === "/watch" || page.pathname.startsWith("/embed/"));
    } catch (_) { return false; }
  },
  pageProbe: async function pageProbe() {
    const empty = {videoId: "", title: "", formats: [], audioSizes: []};
    let videoId = "";
    try {
      const page = new URL(location.href);
      if (page.hostname !== "www.youtube.com" &&
          page.hostname !== "m.youtube.com" &&
          page.hostname !== "www.youtube-nocookie.com") return empty;
      if (page.pathname === "/watch") videoId = page.searchParams.get("v") || "";
      else if (page.pathname.startsWith("/embed/"))
        videoId = page.pathname.slice(7).split("/")[0];
    } catch (_) { return empty; }
    if (!/^[A-Za-z0-9_-]{1,32}$/.test(videoId)) return empty;
    let response;
    try {
      response = document.getElementById("movie_player")?.getPlayerResponse?.() ||
        globalThis.ytInitialPlayerResponse;
    } catch (_) { return empty; }
    if (response?.videoDetails?.videoId !== videoId ||
        (response.playabilityStatus && response.playabilityStatus.status !== "OK") ||
        response.videoDetails.isLive === true ||
        response.videoDetails.isLiveContent === true) return empty;
    let streaming = response.streamingData;
    const key = globalThis.ytcfg?.get?.("INNERTUBE_API_KEY");
    if (!streaming?.adaptiveFormats?.some(format => format?.qualityLabel) &&
        typeof key === "string" && /^[A-Za-z0-9_-]{10,128}$/.test(key)) {
      const controller = new AbortController();
      const timeout = setTimeout(() => controller.abort(), 8000);
      try {
        const endpoint = new URL("/youtubei/v1/player", location.href);
        endpoint.searchParams.set("key", key);
        const result = await fetch(endpoint.href, {
          method: "POST", credentials: "omit", signal: controller.signal,
          headers: {"Content-Type": "application/json"},
          body: JSON.stringify({context: {client: {
            clientName: "ANDROID", clientVersion: "21.26.4",
            androidSdkVersion: 33, osName: "Android", osVersion: "13"
          }}, videoId})
        });
        if (result.ok) {
          const android = await result.json();
          if (android?.videoDetails?.videoId === videoId &&
              android.playabilityStatus?.status === "OK" &&
              (android.streamingData?.formats?.some(format => format?.url) ||
               (android.streamingData?.serverAbrStreamingUrl &&
                android.playerConfig?.mediaCommonConfig?.mediaUstreamerRequestConfig
                  ?.videoPlaybackUstreamerConfig &&
                Array.isArray(android.streamingData?.adaptiveFormats))))
            streaming = android.streamingData;
          if (streaming === android.streamingData)
            response = android;
        }
      } catch (_) { /* A failed optional probe leaves the page's own formats. */ }
      finally { clearTimeout(timeout); }
    }
    const title = typeof response.videoDetails.title === "string"
      ? response.videoDetails.title.slice(0, 180) : "Video";
    function contentBytes(format) {
      const bytes = Number(format.contentLength);
      return Number.isSafeInteger(bytes) && bytes > 0 ? bytes : 0;
    }

    function estimatedBytes(format) {
      const duration = Number(format.approxDurationMs || Number(response.videoDetails.lengthSeconds) * 1000);
      const bitrate = Number(format.averageBitrate);
      if (!Number.isSafeInteger(duration) || duration <= 0 ||
          !Number.isSafeInteger(bitrate) || bitrate <= 0) return 0;
      // Bitrate is in bits per second and the player duration is in milliseconds.
      const bytes = Math.ceil(duration * bitrate / 8000);
      return Number.isSafeInteger(bytes) ? bytes : 0;
    }

    const formats = [];
    const offered = new Set();
    for (const format of Array.isArray(streaming?.formats) ? streaming.formats : []) {
      if (formats.length >= 16) break;
      if (!format || !Number.isInteger(format.itag) || format.itag < 0 ||
          !format.audioQuality || !format.qualityLabel ||
          typeof format.mimeType !== "string" ||
          !format.mimeType.startsWith("video/mp4") ||
          typeof format.url !== "string" ||
          !format.url.startsWith("https://") ||
          format.url.length > 8192) continue;
      const bytes = contentBytes(format);
      formats.push({itag: format.itag, quality: String(format.qualityLabel).slice(0, 32),
        mime: "video/mp4", url: format.url,
        totalBytes: bytes, estimatedBytes: bytes ? 0 : estimatedBytes(format)});
      offered.add(String(format.qualityLabel));
    }
    // The browser's SABR request supplies config and authorization separately.
    // getPlayerResponse often exposes adaptive metadata without either field.
    const adaptive = Array.isArray(streaming?.adaptiveFormats)
      ? streaming.adaptiveFormats : [];
    const audio = new Map();
    for (const format of adaptive) {
      if ([140, 251, 250, 249].includes(format?.itag) &&
          typeof format.mimeType === "string" && format.mimeType.startsWith("audio/") &&
          !audio.has(format.itag)) audio.set(format.itag, format);
    }
    const firstAudio = audio.values().next().value;
    const audioBytes = firstAudio ? contentBytes(firstAudio) : 0;
    if (firstAudio) for (const format of adaptive) {
      if (formats.length >= 16) break;
      if (!Number.isInteger(format?.itag) || format.itag < 1 ||
          format.itag > 100000 || !Number.isInteger(format.height) ||
          format.height < 1 || format.height > 4320 ||
          typeof format.mimeType !== "string" ||
          !format.mimeType.startsWith("video/mp4") ||
          typeof format.qualityLabel !== "string" ||
          offered.has(format.qualityLabel)) continue;
      const bytes = contentBytes(format);
      const total = bytes && audioBytes && Number.isSafeInteger(bytes + audioBytes)
        ? bytes + audioBytes : 0;
      formats.push({itag: format.itag, quality: format.qualityLabel.slice(0, 32),
        mime: "video/mp4", adaptive: true, totalBytes: total,
        videoBytes: bytes || estimatedBytes(format),
        lastModified: typeof format.lastModified === "string" &&
          /^[0-9]{1,20}$/.test(format.lastModified) ? format.lastModified : "",
        xtags: typeof format.xtags === "string" ? format.xtags.slice(0, 512) : ""});
      offered.add(format.qualityLabel);
    }
    const audioSizes = [...audio].map(([itag, format]) =>
      [itag, contentBytes(format) || estimatedBytes(format)]);
    formats.sort((a, b) => (parseInt(b.quality, 10) || 0) -
      (parseInt(a.quality, 10) || 0));
    const details = response.videoDetails;
    const thumbnailUrl = details.thumbnail?.thumbnails?.[0]?.url || "";
    return {videoId, title, formats, audioSizes, author: String(details.author || ""),
      thumbnailUrl, duration: Number(details.lengthSeconds) || 0};
  },
  // Serialized on demand after an explicit refresh/selection. The page event
  // waiter only nudges playback; the background separately waits for a fresh
  // SABR request. Both sides validate the current watch ID to reject SPA races.
  playbackNudge: async function playbackNudge(expectedVideoId) {
    function currentVideoId() {
      try {
        const page = new URL(location.href);
        if (!["www.youtube.com", "m.youtube.com", "www.youtube-nocookie.com"]
            .includes(page.hostname)) return "";
        return page.pathname === "/watch" ? page.searchParams.get("v") || "" :
          page.pathname.startsWith("/embed/") ? page.pathname.slice(7).split("/")[0] : "";
      } catch (_) { return ""; }
    }
    if (typeof expectedVideoId !== "string" ||
        !/^[A-Za-z0-9_-]{1,32}$/.test(expectedVideoId) ||
        currentVideoId() !== expectedVideoId)
      return {videoId: currentVideoId(), nudged: false, eventSeen: false};
    const video = document.querySelector("video");
    if (!video) return {videoId: expectedVideoId, nudged: false, eventSeen: false};
    return new Promise(resolve => {
      let timer, settled = false;
      const events = ["seeked", "timeupdate", "loadeddata", "playing"];
      const cleanup = () => {
        clearTimeout(timer);
        for (const name of events) video.removeEventListener(name, changed, true);
        window.removeEventListener("yt-navigate-start", navigated, true);
      };
      const finish = eventSeen => {
        if (settled) return;
        settled = true;
        cleanup();
        resolve({videoId: currentVideoId(), nudged: true,
          eventSeen: eventSeen && currentVideoId() === expectedVideoId});
      };
      const changed = () => finish(currentVideoId() === expectedVideoId);
      const navigated = () => finish(false);
      for (const name of events) video.addEventListener(name, changed, true);
      window.addEventListener("yt-navigate-start", navigated, true);
      timer = setTimeout(() => finish(false), 3000);
      try {
        if (video.paused) {
          // Do not start playback merely to obtain authorization. The overlay
          // asks the user to keep the video playing and retry.
          finish(false);
        } else if (Number.isFinite(video.currentTime)) {
          // A minimal seek prompts the player to issue a fresh playback request
          // without changing quality or reusing an expired authorization token.
          const target = Math.max(0, video.currentTime - 0.05);
          video.currentTime = target;
        } else finish(false);
      } catch (_) { finish(false); }
    });
  }
};
