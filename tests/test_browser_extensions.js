const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");

function readManifest(directory) {
  return JSON.parse(fs.readFileSync(path.join(directory, "manifest.json"), "utf8"));
}

function runBackground(directory, sandbox) {
  const {background} = readManifest(directory);
  for (const name of background.scripts ?? [background.service_worker])
    vm.runInContext(fs.readFileSync(path.join(directory, name), "utf8"), sandbox);
}

async function verify(directory, globalName, expectedBrowser) {
  let downloadListener;
  let actionListener;
  let headerListener;
  let mediaListener;
  let mediaRedirectListener;
  let mediaRequestListener;
  let historyListener;
  let fragmentListener;
  let committedListener;
  let youtubeRequestListener;
  let tabUpdatedListener;
  let runtimeListener;
  let uniqueIds = false;
  let mediaSequence = 0;
  let youtubeProbes = 0;
  let playbackAfterNudge;
  const manifests = new Map();
  let activeTabId = 7;
  let activeTabUrl = "https://example.invalid/video";
  let youtubeAdaptive = false;
  let youtubeMediaUrl = "https://media.example.invalid/videoplayback?token=fixture";
  let clock = Date.now();
  let storageListener;
  let permissionAddedListener;
  let permissionRemovedListener;
  let legacyMediaScript = true;
  let sessionMedia;
  let headerOptions;
  let nativeListener;
  let disconnectListener;
  let installListener;
  let menuListener;
  const menuItems = [];
  const messages = [];
  const batches = [];
  const hellos = [];
  const canceled = [];
  const badges = [];
  let granted = false;
  const local = {};
  let filterSettings;
  let siteExclusions;
  const configurations = [];
  const wireMessages = [];
  let storageFails = false;
  let cookieReads = 0;
  let cookieRows = [{name: "session", value: "fixture"}];
  const cookieQueries = [];
  const permissionRequests = [];
  const port = {
    postMessage(message) {
      wireMessages.push(message);
      if (message.type === "hello") hellos.push(message);
      else if (message.type === "set_site_exclusions") configurations.push(message);
      else messages.push(message);
    },
    onMessage: { addListener(listener) { nativeListener = listener; } },
    onDisconnect: { addListener(listener) { disconnectListener = listener; } }
  };
  const api = {
    storage: {onChanged: {addListener(listener) { storageListener = listener; }}, sync: {get() {
      return storageFails ? Promise.reject(new Error("fixture storage failure"))
        : Promise.resolve({interceptionFilters: filterSettings, siteExclusions,
            ...(expectedBrowser === "firefox" && {mediaDetection: false})});
    }}, local: {
      get(key) { return Promise.resolve({[key]: local[key]}); },
      set(values) { Object.assign(local, values); return Promise.resolve(); }
    }, session: {
      get() { return Promise.resolve(structuredClone(sessionMedia)); },
      set(value) { sessionMedia = structuredClone(value); return Promise.resolve(); }
    }},
    downloads: {
      onCreated: { addListener(listener) { downloadListener = listener; } },
      cancel(id) { canceled.push(id); return Promise.resolve(); }
    },
    runtime: {getURL: name => `extension://cdm/${name}`,
      onMessage: {addListener(listener) { runtimeListener = listener; }}, onInstalled: {addListener(listener) { installListener = listener; }},
      async sendNativeMessage(name, message) {
        assert.equal(name, "org.cdm.browser");
        batches.push(structuredClone(message));
        return {type: "batch_opened"};
      },
      connectNative(name) {
      assert.equal(name, "org.cdm.browser");
      return port;
    } },
    contextMenus: {
      removeAll(callback) { menuItems.length = 0; callback?.(); return Promise.resolve(); },
      create(item, callback) { menuItems.push(item); callback?.(); return item.id; },
      onClicked: {addListener(listener) { menuListener = listener; }}
    },
    action: {
      onClicked: { addListener(listener) { actionListener = listener; } },
      setBadgeText(value) { badges.push(value.text); },
      setBadgeBackgroundColor() {},
      setTitle() {}
    },
    webNavigation: {
      onCommitted: {addListener(listener) { committedListener = listener; }},
      onReferenceFragmentUpdated: {addListener(listener) { fragmentListener = listener; }},
      onHistoryStateUpdated: {addListener(listener) { historyListener = listener; }}
    },
    tabs: {onUpdated: {addListener(listener) {
      tabUpdatedListener = (tabId, change) => {
        listener(tabId, change);
        if (tabId === 7 && (change.url || change.status === "loading"))
          committedListener({tabId, frameId: 0, url: change.url || activeTabUrl});
      };
    }},
      query() { return Promise.resolve([{id: activeTabId, url: activeTabUrl, title: "Fixture page"}]); }},
    scripting: {
      unregisterContentScripts({ids}) {
        assert.deepEqual(Array.from(ids), ["cdm-media-overlay"]);
        legacyMediaScript = false;
        return Promise.resolve();
      },
      executeScript({target, world, func, args}) {
        if (func.name === "collectPageLinks") {
          assert.equal(world, undefined, "collection must use the isolated world");
          assert.deepEqual(Object.keys(target), ["tabId"]);
          assert.equal(target.tabId, 7);
          return Promise.resolve([{result: func(...args)}]);
        }
        assert.equal(world, "MAIN");
        assert.equal(target.tabId, 7);
        assert.deepEqual(Array.from(target.frameIds), [0]);
        assert.equal(typeof func, "function");
        if (func.name === "playbackNudge" && playbackAfterNudge) {
          youtubeRequestListener(playbackAfterNudge);
          return Promise.resolve([{result: {videoId: args[0], nudged: true}}]);
        }
        youtubeProbes++;
        return Promise.resolve([{result: {videoId: "fixture123", title: "Fixture video",
          audioSizes: [[251, 192], [140, 96]],
          formats: [{itag: 18, quality: "360p", mime: "video/mp4",
            url: `${youtubeMediaUrl}${youtubeProbes}`,
            totalBytes: 2048},
          ...(youtubeAdaptive ? [{itag: 401, quality: "2160p", mime: "video/mp4",
            adaptive: true, totalBytes: 0, videoBytes: 4000}] : [])]}}]);
      }
    },
    permissions: {
      onAdded: {addListener(listener) { permissionAddedListener = listener; }},
      onRemoved: {addListener(listener) { permissionRemovedListener = listener; }},
      request(request) { permissionRequests.push(request);
        return Promise.resolve(granted); },
      contains(details) { return Promise.resolve(details.origins?.includes("<all_urls>") ? granted : true); },
      remove() { return Promise.resolve(true); }
    },
    cookies: {
      getAll(query) { cookieReads++; cookieQueries.push(query); return Promise.resolve(cookieRows); }
    },
    webRequest: {onBeforeRequest: {addListener(listener, filter, options) {
      if (options?.includes("requestBody")) youtubeRequestListener = listener;
      else mediaRequestListener = listener;
    }}, onBeforeRedirect: {addListener(listener) { mediaRedirectListener = listener; }},
    onHeadersReceived: {addListener(listener, filter, options) {
      mediaListener = listener;
      assert.deepEqual(Array.from(options), ["responseHeaders"]);
    }}, onSendHeaders: { addListener(listener, _filter, options) {
      headerListener = listener;
      headerOptions = options;
    } } }
  };
  const context = {
    [globalName]: api,
    crypto: { randomUUID: () => uniqueIds ? `media-${++mediaSequence}` : "browser-test-request" },
    Date: {now: () => clock},
    console, URL, TextEncoder, TextDecoder, Uint8Array, btoa, setTimeout, clearTimeout,
    async fetch(url) {
      const manifest = manifests.get(url);
      if (!manifest) return {ok: false};
      const bytes = new TextEncoder().encode(manifest);
      return {ok: true, url, body: {getReader() {
        let sent = false;
        return {async read() {
          if (sent) return {done: true};
          sent = true;
          return {done: false, value: bytes};
        }};
      }}};
    },
    importScripts(...names) {
      for (const name of names)
        vm.runInContext(fs.readFileSync(path.join(directory, name), "utf8"), sandbox);
    }
  };
  const sandbox = vm.createContext(context);
  runBackground(directory, sandbox);
  assert.equal(vm.runInContext("typeof cdmLog", sandbox), "object");
  assert.equal(vm.runInContext("typeof cdmLog.debug", sandbox), "function");
  assert.equal(vm.runInContext("cdmLog._enabled", sandbox), false);
  assert.equal(typeof downloadListener, "function");
  assert.equal(typeof actionListener, "function");
  assert.equal(typeof headerListener, "function");
  assert.equal(typeof installListener, "function");
  assert.equal(typeof menuListener, "function");
  await installListener();
  assert.equal(menuItems.length, 3);
  assert.deepEqual(Array.from(menuItems[0].contexts), ["link"]);
  assert.deepEqual(Array.from(menuItems[1].contexts), ["page"]);
  assert.deepEqual(Array.from(menuItems[0].targetUrlPatterns),
                   ["http://*/*", "https://*/*"]);
  assert.equal(menuItems[2].id, "cdm-download-all-links");
  assert.equal(menuItems[2].title, "Download all links with CDM");
  await installListener();
  assert.equal(menuItems.length, 3, "install/update must replace menu items");
  assert.equal(legacyMediaScript, false);
  assert(headerOptions.includes("requestHeaders"));
  assert.equal(headerOptions.includes("extraHeaders"), true,
    `${expectedBrowser} must attempt rich header observation`);
  await downloadListener({ id: 7, state: "in_progress",
    url: "https://example.invalid/file.zip", filename: "/tmp/file.zip",
    totalBytes: 120, referrer: "https://example.invalid/" });
  assert.deepEqual(canceled, [7]);
  assert.equal(messages.length, 1);
  assert.equal(messages[0].type, "download_offer");
  assert.equal(messages[0].filename, "file.zip");
  assert.equal(messages[0].browser, expectedBrowser);
  assert.equal(messages[0].request_id, "browser-test-request");
  assert.equal(hellos.length, 1);
  assert.equal(hellos[0].protocol, 1);
  assert.equal(hellos[0].browser, expectedBrowser);
  assert.equal(permissionRequests.length, 0);
  assert.equal(cookieReads, 0);
  assert.equal(messages[0].cookie, undefined);
  assert.equal(messages[0].user_agent, undefined);
  assert.equal(messages[0].referer, undefined);
  assert.equal(messages[0].referrer, "");
  granted = true;
  await actionListener({url: "https://example.invalid/page"});
  assert.equal(permissionRequests.length, 1);
  assert.deepEqual(Array.from(permissionRequests[0].origins), ["<all_urls>"]);
  assert.equal(permissionRequests[0].permissions, undefined);
  headerListener({url: "https://example.invalid/private.zip",
    requestHeaders: [{name: "User-Agent", value: "Browser UA"},
      {name: "Referer", value: "https://example.invalid/page"}]});
  await downloadListener({id: 9, state: "in_progress",
    url: "https://example.invalid/private.zip", filename: "private.zip"});
  assert.equal(messages.at(-1).cookie, "session=fixture");
  const element = (localName, raw, currentSrc) => ({
    localName, currentSrc,
    getAttribute(name) {
      return name === (localName === "a" ? "href" : "src") ? raw : null;
    }
  });
  let pageElements = [
    {...element("a", "/mod/resource/view.php?id=3"), innerText: " CT 1 Announcement ",
      closest: () => ({querySelector: () => ({textContent: "PDF"})})},
    element("a", "../file.zip"),
    element("a", "https://example.invalid/file.zip"),
    element("a", "https://example.invalid/file.zip?alternate=1"),
    element("a", "https://example.invalid/file.zip#section#"),
    element("a", "https://elsewhere.invalid/doc.pdf"),
    element("a", "http://elsewhere.invalid/plain.pdf"),
    ...["javascript:void(0)", "mailto:test@example.invalid", "blob:https://example.invalid/id",
        "data:text/plain,fixture", "ftp://example.invalid/file", "#", " ", "/empty#",
        "https://user:password@example.invalid/"].map(url => element("a", url)),
    element("video", "/fallback.webm", "https://cdn.invalid/current.mp4"),
    element("source", "https://cdn.invalid/current.mp4"),
    element("audio", "/sound.mp3"),
    element("img", null, "https://example.invalid/photo.webp")
  ];
  sandbox.location = {href: activeTabUrl};
  sandbox.document = {
    baseURI: "https://example.invalid/assets/",
    querySelectorAll(selector) {
      assert.equal(selector, "a[href], video, audio, img, source[src], track[src]");
      return pageElements;
    }
  };
  const clickBatch = () => menuListener({menuItemId: "cdm-download-all-links"},
    {id: 7, url: activeTabUrl});
  const cookieReadsBeforeBatch = cookieReads;
  const permissionRequestsBeforeBatch = permissionRequests.length;
  await clickBatch();
  assert.deepEqual(batches[0], {type: "batch_add", truncated: false, urls: [
    {url: "https://example.invalid/mod/resource/view.php?id=3", label: "CT 1 Announcement", download: "", badge: "PDF"},
    "https://example.invalid/file.zip", "https://example.invalid/file.zip?alternate=1",
    "https://example.invalid/file.zip#section#",
    "https://elsewhere.invalid/doc.pdf", "http://elsewhere.invalid/plain.pdf",
    "https://cdn.invalid/current.mp4", "https://example.invalid/fallback.webm",
    "https://example.invalid/sound.mp3", "https://example.invalid/photo.webp"
  ]});
  assert.equal(cookieReads, cookieReadsBeforeBatch);
  assert.equal(permissionRequests.length, permissionRequestsBeforeBatch);
  pageElements = Array.from({length: 501}, (_, i) => element("a", `/file${i}.pdf`));
  await clickBatch();
  assert.equal(batches[1].urls.length, 500);
  assert.equal(batches[1].truncated, true);
  pageElements = Array.from({length: 500}, (_, i) =>
    element("a", `/${i}/${"x".repeat(2000)}`));
  await clickBatch();
  assert(batches[2].urls.length < 500);
  assert.equal(batches[2].truncated, true);
  assert(Buffer.byteLength(JSON.stringify(batches[2])) <= 512 * 1024);
  pageElements = [];
  await clickBatch();
  sandbox.location = {href: "https://elsewhere.invalid/"};
  await clickBatch();
  assert.equal(batches.length, 3, "empty or changed pages must not be sent");
  assert.equal(messages.at(-1).user_agent, "Browser UA");
  assert.equal(messages.at(-1).referer, "https://example.invalid/page");
  assert.equal(messages.at(-1).referrer, "https://example.invalid/page");
  assert.equal(cookieReads, 1);
  headerListener({url: "https://example.invalid/other.zip",
    requestHeaders: [{name: "User-Agent", value: "Wrong URL"}]});
  await downloadListener({id: 12, state: "in_progress",
    url: "https://example.invalid/no-header.zip"});
  assert.equal(messages.at(-1).user_agent, undefined);
  cookieRows = [{name: "session", value: "x".repeat(4097)}];
  headerListener({url: "https://example.invalid/unsafe.zip",
    requestHeaders: [{name: "User-Agent", value: "bad\r\nheader"},
      {name: "Referer", value: "x".repeat(2049)}]});
  await downloadListener({id: 13, state: "in_progress",
    url: "https://example.invalid/unsafe.zip"});
  assert.equal(messages.at(-1).cookie, undefined);
  assert.equal(messages.at(-1).user_agent, undefined);
  assert.equal(messages.at(-1).referer, undefined);
  await downloadListener({id: 14, state: "in_progress", incognito: true,
    url: "https://example.invalid/incognito.zip"});
  assert.equal(messages.at(-1).cookie, undefined);
  assert.equal(cookieReads, 3);
  granted = false; // Browser permissions revoked while the toggle is on.
  permissionRemovedListener({origins: ["<all_urls>"]});
  await downloadListener({id: 15, state: "in_progress",
    url: "https://example.invalid/revoked.zip"});
  assert.equal(messages.at(-1).cookie, undefined);
  assert.equal(cookieReads, 3);
  granted = true;
  permissionAddedListener({origins: ["<all_urls>"]});
  await new Promise(setImmediate);
  await actionListener({url: "https://example.invalid/page"});
  await downloadListener({id: 10, state: "in_progress",
    url: "https://example.invalid/off.zip"});
  assert.equal(permissionRequests.length, 1, "an existing grant skips the prompt");
  assert.equal(cookieReads, 4);
  granted = false;
  permissionRemovedListener({origins: ["<all_urls>"]});
  await actionListener({url: "https://denied.invalid/page"});
  await downloadListener({id: 11, state: "in_progress",
    url: "https://denied.invalid/file.zip"});
  assert.equal(messages.at(-1).cookie, undefined);
  await downloadListener({ id: 8, state: "in_progress", url: "blob:unsupported" });
  assert.equal(messages.length, 8);
  const cancelCount = canceled.length;
  await menuListener({menuItemId: "cdm-download-link",
    linkUrl: "https://example.invalid/manual.zip",
    pageUrl: "https://example.invalid/page"}, {incognito: false});
  assert.equal(messages.at(-1).url, "https://example.invalid/manual.zip");
  assert.equal(messages.at(-1).type, "download_offer");
  assert.equal(messages.at(-1).total_bytes, 0);
  assert.equal(messages.at(-1).cookie, undefined);
  await menuListener({menuItemId: "cdm-download-page",
    pageUrl: "https://example.invalid/page"}, {});
  assert.equal(messages.at(-1).url, "https://example.invalid/page");
  assert.equal(messages.at(-1).filename, "");
  assert.equal(canceled.length, cancelCount, "explicit offers must not cancel downloads");
  const offered = messages.length;
  await menuListener({menuItemId: "cdm-download-link", linkUrl: "javascript:alert(1)"}, {});
  await menuListener({menuItemId: "unknown", linkUrl: "https://example.invalid/file"}, {});
  assert.equal(messages.length, offered);
  granted = true;
  cookieRows = [{name: "session", value: "manual-fixture"}];
  await actionListener({url: "https://example.invalid/page"});
  await menuListener({menuItemId: "cdm-download-link",
    linkUrl: "https://example.invalid/session.zip",
    pageUrl: "https://example.invalid/page"}, {});
  assert.equal(messages.at(-1).cookie, "session=manual-fixture");
  assert.equal(messages.at(-1).referer, "https://example.invalid/page");
  await menuListener({menuItemId: "cdm-download-page",
    pageUrl: "https://example.invalid/private"}, {incognito: true});
  assert.equal(messages.at(-1).cookie, undefined);
  nativeListener({ type: "error", request_id: "browser-test-request",
    error: "host unavailable" });
  assert.equal(badges.at(-1), "!");
  nativeListener({ type: "offer_registered", request_id: "browser-test-request" });
  assert.equal(badges.at(-1), "ON");
  assert.equal(typeof disconnectListener, "function");
  let nextAutomaticId = 30;
  async function automatic(item, expected) {
    const before = messages.length;
    const cancels = canceled.length;
    await downloadListener({id: nextAutomaticId++, state: "in_progress",
      url: "https://example.invalid/file.zip", totalBytes: 128, ...item});
    assert.equal(messages.length - before, expected ? 1 : 0, JSON.stringify(item));
    assert.equal(canceled.length - cancels, expected ? 1 : 0);
    if (!expected) assert.equal(badges.at(-1), "SKIP");
  }
  const armedPage = "http://127.0.0.1:8765/#cdm-refresh=refresh-1234567890abcdef-";
  const link = "http://127.0.0.1:8765/refresh-test.bin?token=fresh";
  const target = link + "&redirected=1";
  if (expectedBrowser === "firefox") {
    fragmentListener({tabId: 73, frameId: 0, url: armedPage});
    await automatic({tabId: 17}, true);
    assert.equal(messages.at(-1).request_id, "browser-test-request");
    const request = {tabId: 73, frameId: 0, requestId: "refresh-click", method: "GET"};
    mediaRequestListener({...request, url: link});
    await mediaListener({...request, url: target, statusCode: 200, responseHeaders: []});
    await automatic({url: link, cookieStoreId: "firefox-container-1"}, true);
    assert.equal(messages.at(-1).request_id, "browser-test-request");
    // Firefox does not expose tabId on DownloadItem. Its default store can be
    // present here even when the matching webRequest omitted the store.
    await automatic({url: link, cookieStoreId: "firefox-default", referrer: armedPage.split("#")[0]}, true);
    assert.equal(messages.at(-1).url, target);
  } else {
    tabUpdatedListener(73, {url: armedPage});
    await automatic({tabId: 73}, true);
  }
  assert.equal(messages.at(-1).request_id, "refresh-1234567890abcdef-browser-test-request");
  tabUpdatedListener(73, {url: armedPage});
  await automatic({tabId: 73}, true);
  assert.equal(messages.at(-1).request_id, "browser-test-request");
  filterSettings = {minSizeBytes: 128};
  await automatic({totalBytes: 127}, false);
  await automatic({totalBytes: 128}, true);
  await automatic({totalBytes: -1}, false);
  await automatic({totalBytes: 0}, false);
  filterSettings = {extensionsAllow: [".ZIP", "tar.gz"], mimeAllow: ["application/pdf"],
    extensionsDeny: ["exe"], mimeDeny: ["video/*"]};
  await automatic({filename: "file.ZIP"}, true);
  await automatic({url: "https://example.invalid/file%2Etar.gz?ignore=.exe"}, true);
  await automatic({filename: "file.pdf", mime: "Application/PDF; charset=utf-8"}, true);
  await automatic({filename: "file.exe", mime: "application/pdf"}, false);
  await automatic({filename: "file.zip", mime: "video/mp4"}, false);
  await automatic({filename: "file.txt", mime: "text/plain"}, false);
  const reads = cookieReads;
  filterSettings = {minSizeBytes: 1000000, extensionsDeny: ["zip"]};
  await automatic({}, false);
  assert.equal(cookieReads, reads, "skipped downloads must not collect context");
  const manual = messages.length;
  await menuListener({menuItemId: "cdm-download-link",
    linkUrl: "https://example.invalid/explicit.zip"}, {});
  assert.equal(messages.length, manual + 1, "manual choices bypass filters");
  storageFails = true;
  await automatic({}, false);
  storageFails = false;
  filterSettings = {minSizeBytes: -1};
  await automatic({}, false);
  filterSettings = undefined;
  await automatic({totalBytes: -1}, true);
  siteExclusions = ["*.EXAMPLE.invalid."];
  const contextReads = cookieReads;
  await automatic({}, false);
  await automatic({url: "https://sub.example.invalid/file.zip"}, false);
  assert.equal(cookieReads, contextReads);
  await automatic({url: "https://notexample.invalid/file.zip"}, true);
  await automatic({url: "https://example.invalid.evil.invalid/file.zip"}, true);
  const explicit = messages.length;
  await menuListener({menuItemId: "cdm-download-link",
    linkUrl: "https://example.invalid/manual.zip"}, {});
  assert.equal(messages.length, explicit + 1);
  assert.equal(messages.at(-1).automatic, false);
  assert.equal(configurations.at(-1).sites[0], "*.example.invalid");
  assert.equal(wireMessages.find(message => message.type === "set_site_exclusions").type,
    "set_site_exclusions");
  assert.equal(wireMessages.at(-2).type, "set_site_exclusions");
  siteExclusions = ["sub.example.invalid"];
  await automatic({}, true);
  assert.equal(messages.at(-1).automatic, true);
  await automatic({url: "https://sub.example.invalid/file.zip"}, false);
  siteExclusions = [".*regex.invalid"];
  await automatic({}, false);
  assert.equal(typeof mediaListener, "function");
  assert.equal(typeof runtimeListener, "function");
  siteExclusions = undefined;
  filterSettings = undefined;
  const driveUrl = "https://drive.usercontent.google.com/download?id=fixture";
  await mediaListener({url: driveUrl, method: "GET", statusCode: 200, tabId: -1,
    responseHeaders: [{name: "Content-Disposition",
      value: "attachment; filename=\"fallback.pdf\"; FILENAME*=Utf-8''DM%20Book.pdf"},
      {name: "Content-Length", value: "8192"}]});
  await automatic({url: "https://drive.google.com/file", finalUrl: driveUrl,
    filename: "download", mime: "application/pdf", totalBytes: -1}, true);
  assert.equal(messages.at(-1).total_bytes, 8192);
  assert.equal(messages.at(-1).filename, "DM Book.pdf");
  assert.equal(messages.at(-1).suggested_filename, "DM Book.pdf");
  const driveSource = "https://drive.google.com/uc?id=fixture";
  mediaRedirectListener({url: driveSource, redirectUrl: driveUrl, method: "GET", tabId: 7});
  await automatic({url: driveSource, filename: "download", mime: "application/pdf"}, true);
  assert.equal(messages.at(-1).url, driveUrl);
  assert.equal(messages.at(-1).suggested_filename, "DM Book.pdf");
  assert(cookieQueries.some(query => query.url === driveUrl));
  await automatic({url: "https://drive.usercontent.google.com/download?id=unresolved",
    filename: "download", mime: "application/pdf"}, true);
  assert.equal(messages.at(-1).suggested_filename, undefined);
  const response = {url: "https://example.invalid/master.M3U8?fixture=1", tabId: 7,
    method: "GET", statusCode: 200, responseHeaders: []};
  const beforeMedia = messages.length;
  const beforeMediaCancel = canceled.length;
  function callRuntime(message, url = "extension://cdm/popup.html") {
    return new Promise(resolve => {
      const keep = runtimeListener(message, {url}, resolve);
      if (keep !== true) resolve(undefined);
    });
  }
  uniqueIds = true;
  assert.equal(typeof permissionAddedListener, "function");
  assert.equal(typeof permissionRemovedListener, "function");
  await mediaListener(response);
  await mediaListener(response);
  let candidates = await callRuntime({type: "cdm_popup_media"});
  assert.equal(candidates.length, 1);
  assert.equal(candidates[0].kind, "hls");
  assert.equal(sessionMedia.mediaCandidates[0][1].id, candidates[0].id);
  assert(!Object.hasOwn(sessionMedia.mediaCandidates[0][1], "context"));
  assert(!Object.hasOwn(candidates[0], "url"));
  assert.equal(messages.length, beforeMedia, "detection must not open native offers");
  assert(!Object.hasOwn(candidates[0], "cookie"));
  const listMedia = () => callRuntime({type: "cdm_popup_media"});
  const offerMedia = (row, selection) => callRuntime({type: "cdm_popup_media_offer",
    id: row.id, frameId: row.frameId, selection});
  activeTabId = 8;
  assert.deepEqual(Array.from(await listMedia()), []);
  assert.equal((await offerMedia(candidates[0])).ok, false);
  activeTabId = 7;
  for (const sender of ["https://example.invalid/", "extension://cdm/options.html"]) {
    assert.equal(await callRuntime({type: "cdm_popup_media"}, sender), undefined);
    assert.equal(await callRuntime({type: "cdm_popup_media_offer", id: candidates[0].id,
      frameId: 0}, sender), undefined);
  }
  granted = false;
  permissionRemovedListener({permissions: ["cookies"]});
  await new Promise(setImmediate);
  const selected = await offerMedia(candidates[0]);
  assert.equal(selected.ok, true);
  assert.equal(messages.at(-1).type, "media_offer");
  assert.equal(messages.at(-1).kind, "hls");
  assert.equal(messages.at(-1).automatic, false);
  assert.equal(messages.at(-1).cookie, undefined);
  assert.equal(canceled.length, beforeMediaCancel, "media selection must not cancel downloads");
  assert.equal((await listMedia())[0].id, candidates[0].id);
  tabUpdatedListener(7, {status: "loading"});
  assert.equal(await callRuntime({type: "cdm_site_probe_tab", explicit: true}, activeTabUrl), undefined);
  assert.equal(await callRuntime({type: "cdm_site_select_tab", id: "18"}, activeTabUrl), undefined);
  assert.equal(wireMessages.some(message => message.type === "site_probe"), false);
  const youtubePage = "https://www.youtube.com/watch?v=fixture123";
  activeTabUrl = youtubePage;
  const [ytRows, secondRead] = await Promise.all([listMedia(), listMedia()]);
  assert.equal(secondRead[0].id, ytRows[0].id);
  assert.equal(youtubeProbes, 1, "concurrent popup reads share discovery");
  assert.equal(ytRows.length, 1);
  assert.equal(ytRows[0].quality, "360p");
  assert.equal(ytRows[0].totalBytes, 2048);
  assert(!Object.hasOwn(ytRows[0], "url"));
  activeTabUrl = "https://example.invalid/watch?v=fixture123";
  assert.equal((await listMedia()).length, 0);
  activeTabUrl = youtubePage;
  assert.equal((await offerMedia(ytRows[0])).ok, true);
  assert.equal(youtubeProbes, 2, "refresh the signed URL before offering it");
  assert.equal(messages.at(-1).kind, "video");
  assert.equal(messages.at(-1).url,
    "https://media.example.invalid/videoplayback?token=fixture2");
  assert.equal(messages.at(-1).filename, "Fixture video 360p.mp4");
  assert.equal(messages.at(-1).referrer, youtubePage);
  assert.equal(messages.at(-1).cookie, undefined);
  clock += 5001;
  youtubeAdaptive = true;
  assert.equal(typeof youtubeRequestListener, "function");
  const sabrBody = new Uint8Array([0x2a, 3, 1, 2, 3,
    0x82, 1, 3, 8, 0x8c, 1, 0x8a, 1, 3, 8, 0x91, 3,
    0x9a, 1, 34, 0x12, 32, ...Array(32).fill(7)]);
  const playback = {method: "POST", tabId: 7, frameId: 3, documentUrl: youtubePage,
    initiator: "https://www.youtube.com",
    url: "https://rr1.googlevideo.com/videoplayback?sabr=1",
    requestBody: {raw: [{bytes: sabrBody.buffer}]}};
  youtubeRequestListener(playback);
  const differentFrame = await listMedia();
  assert.equal(differentFrame.at(-1).refreshRequired, true,
    "SABR authorization must stay in the frame that generated it");
  youtubeRequestListener({...playback, frameId: 0, documentUrl: undefined});
  const adaptiveRows = await listMedia();
  assert.equal(adaptiveRows.length, 2);
  assert.equal(adaptiveRows[1].quality, "2160p");
  const adaptiveOffer = await offerMedia(adaptiveRows[1]);
  assert.equal(adaptiveOffer.ok, true, JSON.stringify(adaptiveOffer));
  assert.equal(messages.at(-1).youtube_itag, 401);
  assert.equal(messages.at(-1).youtube_height, 2160);
  assert.equal(messages.at(-1).youtube_sabr_url,
    "https://rr1.googlevideo.com/videoplayback?sabr=1");
  assert.equal(messages.at(-1).youtube_request,
    btoa(String.fromCharCode(...sabrBody)));
  assert.equal(messages.at(-1).url, youtubePage);
  assert.equal(messages.at(-1).filename, "Fixture video 2160p.mp4");
  assert.equal(messages.at(-1).total_bytes, 4096);
  const sabrOfferId = messages.at(-1).request_id;
  const nextBody = new Uint8Array([...sabrBody, 0x1a, 3, 4, 5, 6]);
  nextBody[2] = 9; // updated ustreamer config
  nextBody[sabrBody.length - 1] = 8; // rotated playback token
  nextBody[19] += 5; // playback cookie in the streamer context
  const refreshedUrl = "https://rr2.googlevideo.com/videoplayback?sabr=1";
  youtubeRequestListener({...playback, frameId: 0, documentUrl: undefined,
    url: refreshedUrl, requestBody: {raw: [{bytes: nextBody.buffer}]}});
  nativeListener({type: "youtube_context_needed", request_id: sabrOfferId, challenge: 42});
  await new Promise(setImmediate);
  assert.equal(messages.at(-1).type, "youtube_context");
  assert.equal(messages.at(-1).challenge, 42);
  assert.equal(messages.at(-1).youtube_sabr_url, refreshedUrl);
  assert.equal(messages.at(-1).youtube_request, btoa(String.fromCharCode(...nextBody)));
  playbackAfterNudge = {...playback, frameId: 0,
    url: "https://rr3.googlevideo.com/videoplayback?sabr=1",
    requestBody: {raw: [{bytes: nextBody.buffer}]}};
  nativeListener({type: "youtube_context_needed", request_id: sabrOfferId, challenge: 43});
  await new Promise(setImmediate);
  assert.equal(messages.at(-1).challenge, 43);
  assert.equal(messages.at(-1).youtube_sabr_url, playbackAfterNudge.url,
    "request a new player capture when the cache has already been used");
  playbackAfterNudge = undefined;
  tabUpdatedListener(7, {url: "https://www.youtube.com/watch?v=another1234"});
  nativeListener({type: "youtube_context_needed", request_id: sabrOfferId, challenge: 44});
  await new Promise(setImmediate);
  assert.equal(messages.at(-1).challenge, 44);
  assert.equal(messages.at(-1).youtube_request, undefined,
    "never provide playback authorization after leaving the original frame");
  const afterNavigation = await listMedia();
  assert.equal(afterNavigation.length, 2,
    "adaptive metadata stays visible after navigation without reusing authorization");
  assert.equal(afterNavigation.at(-1).refreshRequired, true,
    "navigation must require fresh playback authorization");
  clock += 5001;
  youtubeAdaptive = false;
  youtubeMediaUrl = "https://127.0.0.1/private?token=fixture";
  assert.equal((await listMedia()).length, 0, "player data must not offer loopback URLs");
  activeTabUrl = "https://example.invalid/page";
  await mediaListener({...response, url: "https://example.invalid/direct.mp4"});
  const pageRows = await listMedia();
  assert.equal((await offerMedia(pageRows[0])).ok, true);
  assert.equal(messages.at(-1).type, "media_offer");
  assert.equal(messages.at(-1).kind, "video");
  const descriptor = messages.at(-1).media_descriptor;
  assert.equal(descriptor?.version, 1);
  assert.equal(descriptor.page_url, "https://example.invalid/page");
  assert.equal(descriptor.video_tracks[0].transport, "http");
  assert.equal(descriptor.video_tracks[0].url, messages.at(-1).url);
  assert.equal((await listMedia())[0].id, pageRows[0].id);
  tabUpdatedListener(7, {status: "loading"});
  await mediaListener({...response, frameId: 1,
    url: "https://example.invalid/embedded.m3u8"});
  const embeddedRows = await listMedia();
  assert.equal(embeddedRows.length, 1);
  assert.equal(embeddedRows[0].frameId, 1);
  assert.equal((await offerMedia({...embeddedRows[0], frameId: 0})).ok, false);
  assert.equal((await offerMedia(embeddedRows[0])).ok, true);
  tabUpdatedListener(7, {status: "loading"});
  await mediaListener({...response, url: "https://example.invalid/manifest",
    responseHeaders: [{name: "Content-Type", value: "Application/Dash+XML; charset=utf-8"}]});
  candidates = await listMedia();
  assert.equal(candidates[0].kind, "dash");
  await mediaListener({...response, url: "https://example.invalid/movie.mp4"});
  await mediaListener({...response, url: "https://example.invalid/stream",
    responseHeaders: [{name: "content-type", value: "video/webm"}]});
  assert.equal((await listMedia()).length, 3);
  await mediaListener({...response, url: "https://example.invalid/ranged.mp4",
    statusCode: 206, responseHeaders: [{name: "Content-Range", value: "bytes 0-999/5000"}]});
  await mediaListener({...response, url: "https://example.invalid/chunk.m4s",
    responseHeaders: [{name: "Content-Type", value: "video/mp4"}]});
  await mediaListener({...response, url: "https://example.invalid/tiny.mp4",
    responseHeaders: [{name: "Content-Type", value: "video/mp4"},
      {name: "Content-Length", value: "8192"}]});
  assert.equal((await listMedia()).length, 3,
    "playback fragments must not appear as complete videos");
  for (const item of [{...response, incognito: true}, {...response, statusCode: 404},
      {...response, method: "POST"}, {...response, tabId: -1},
      {...response, url: "blob:https://example.invalid/fixture"}])
    await mediaListener(item);
  assert.equal((await listMedia()).length, 3);
  siteExclusions = ["*.example.invalid"];
  storageListener({siteExclusions: {newValue: siteExclusions}}, "sync");
  await mediaListener({...response, url: "https://example.invalid/excluded.mpd"});
  assert.equal((await listMedia()).length, 0);
  siteExclusions = undefined;
  storageListener({siteExclusions: {newValue: siteExclusions}}, "sync");
  for (let i = 0; i < 80; i++)
    await mediaListener({...response, url: `https://example.invalid/segment-${i}.mp4`});
  candidates = await listMedia();
  assert.equal(candidates.length, 3);
  assert(candidates.some(c => c.kind === "dash"), "segments must not crowd out manifests");
  clock += 600001;
  assert.equal((await listMedia()).length, 0);
  await mediaListener({...response, type: "media", url: "https://cdn.example.invalid/listen",
    statusCode: 206, responseHeaders: [
      {name: "Content-Type", value: "audio/aac"},
      {name: "Content-Range", value: "bytes 0-999/5000"},
      {name: "Content-Disposition", value: 'inline; filename="episode.aac"'}
    ]});
  await mediaListener({...response, type: "media", url: "https://cdn.example.invalid/opaque-player",
    responseHeaders: [{name: "Content-Type", value: "video/mp4"}]});
  const discovered = await listMedia();
  assert.equal(discovered.length, 2);
  const audio = discovered.find(row => row.kind === "audio");
  assert.equal(audio.filename, "episode.aac");
  assert.equal(audio.totalBytes, 5000);
  assert.equal((await offerMedia(audio)).ok, true);
  assert.equal(messages.at(-1).kind, "video", "direct audio uses the existing direct media protocol");
  assert.equal(messages.at(-1).mime, "audio/aac");
  assert.equal(messages.at(-1).url, "https://cdn.example.invalid/listen");
  assert.equal((await listMedia()).length, 2);

  // A signed query can identify an entirely different file on the same CDN path.
  for (const token of ["one", "two"])
    await mediaListener({...response, url: `https://example.invalid/master.m3u8?token=${token}`});
  assert.equal((await listMedia()).length, 4);
  tabUpdatedListener(7, {status: "loading"});
  assert.equal((await listMedia()).length, 0);
  const master = "https://example.invalid/catalog/master.m3u8";
  const child = "https://example.invalid/catalog/low.m3u8?token=signed";
  const dash = "https://example.invalid/catalog/dash.mpd";
  const fragment = "https://example.invalid/catalog/opaque";
  manifests.set(master, `#EXTM3U
#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="stereo",NAME="Main",DEFAULT=YES,URI="sound.m3u8"
#EXT-X-STREAM-INF:BANDWIDTH=1200,RESOLUTION=640x360,AUDIO="stereo"
low.m3u8?token=signed
#EXT-X-STREAM-INF:BANDWIDTH=4200,RESOLUTION=1920x1080
high.m3u8
`);
  manifests.set(child, "#EXTM3U\n#EXTINF:2,\nopaque\n#EXT-X-ENDLIST");
  manifests.set(dash, `<MPD type="static"><Period><AdaptationSet contentType="video">
<SegmentTemplate media="chunk-$Number$.m4s"/>
<Representation bandwidth="1200" width="640" height="360"/>
<Representation bandwidth="4200" width="1920" height="1080"><BaseURL>high/</BaseURL></Representation>
</AdaptationSet></Period></MPD>`);
  await mediaListener({...response, url: fragment,
    responseHeaders: [{name: "Content-Type", value: "video/mp4"}]});
  await mediaListener({...response, url: child});
  await mediaListener({...response, url: master});
  await mediaListener({...response, url: dash});
  await mediaListener({...response, type: "media", url: "https://example.invalid/direct.mp4"});
  const formats = await listMedia();
  assert.equal(formats.length, 3, "hide child renditions already represented by a master");
  for (const kind of ["hls", "dash"]) {
    const stream = formats.find(row => row.kind === kind);
    assert.deepEqual(Array.from(stream.tracks.video, track => [track.quality, track.id]),
      [["1080p", "v1.4200"], ["360p", "v0.1200"]]);
    assert.equal((await offerMedia(stream, {video: "v0.1200"})).ok, true);
    assert.equal(messages.at(-1).selection.video, kind === "hls" ? "" : "v0.1200");
    assert.equal(messages.at(-1).url, kind === "hls" ? child : dash);
    if (kind === "hls") assert.equal(messages.at(-1).hls_audio_url, new URL("sound.m3u8", master).href);
  }
  assert.doesNotMatch(JSON.stringify(formats), /low\.m3u8|token=signed|chunk-|opaque/);
  assert.doesNotMatch(JSON.stringify(sessionMedia), /"references"/);
  tabUpdatedListener(7, {status: "loading"});
  const player = "https://geo.dailymotion.com/player/example.html?video=fixture";
  const catalog = "https://cdndirector.dailymotion.com/cdn/manifest/video/fixture.m3u8";
  const rendition = "https://vod.dmcdn.net/video/fmp4/fixture/manifest.m3u8";
  manifests.set(catalog, manifests.get(master).replace("low.m3u8?token=signed", rendition));
  await mediaListener({...response, frameId: 2, url: catalog, initiator: "https://geo.dailymotion.com"});
  await mediaListener({...response, frameId: 2, url: rendition, documentUrl: player});
  await mediaListener({...response, frameId: 2, url: catalog + "?backup=1", documentUrl: player});

  const playerList = await listMedia();
  assert.equal(playerList.length, 1, "CDN copies must appear as one embedded video");
  assert.equal((await offerMedia(playerList[0])).ok, true);
  assert.equal(messages.at(-1).filename, "Fixture page.m3u8");
  assert.equal(messages.at(-1).referrer, "https://geo.dailymotion.com/");
  assert.equal(messages.at(-1).url, catalog);
  assert.equal(messages.at(-1).selection.video, "");
  assert(!Object.hasOwn(messages.at(-1), "cookie"));

  tabUpdatedListener(7, {status: "loading"});
  // Reproduce an embed with opaque frame metadata and an unreadable redirect.
  const redirected = "https://vod.cf.dmcdn.net/opaque/playlist.m3u8";
  const requestId = "master-redirect";
  mediaRequestListener?.({...response, frameId: 2, requestId, url: catalog});
  mediaRedirectListener({...response, frameId: 2, requestId, url: catalog, redirectUrl: redirected});
  await mediaListener({...response, frameId: 2, requestId, url: redirected});
  for (const height of [480, 720, 1080])
    await mediaListener({...response, frameId: 2,
      url: `https://vod.cf.dmcdn.net/video/fmp4/fixture/${height}/manifest.m3u8`});
  const opaque = await listMedia();
  assert.equal(opaque.length, 1);
  for (let attempt = 0; attempt < 2; attempt++) {
    const result = await offerMedia(opaque[0]);
    assert.equal(result.ok, true, "an offer can be reopened after a cancel or failed probe");
    assert.equal(messages.at(-1).url, redirected);
    assert.equal(messages.at(-1).filename, "Fixture page.m3u8");
    assert.equal(messages.at(-1).referrer, "https://geo.dailymotion.com/");
    const next = await listMedia();
    assert.deepEqual(Array.from(next, row => row.id), [opaque[0].id]);
  }

  const asset = "https://vod.cf.dmcdn.net/sec/video/fmp4/1234/";
  const picture = asset + "h264_hd/ticket/manifest.m3u8";
  const sound = asset + "aac_q2_0/ticket/manifest.m3u8";
  for (const url of [picture, sound])
    await mediaListener({...response, frameId: 2, url});
  const paired = await listMedia();
  assert.equal(paired.length, 1);
  for (let i = 0; i < 2; i++) {
    assert.equal((await offerMedia(paired[0])).ok, true);
    assert.equal(messages.at(-1).url, picture);
    assert.equal(messages.at(-1).hls_audio_url, sound);
  }

  const low = asset + "h264_sd/ticket/manifest.m3u8";
  await mediaListener({...response, frameId: 2, url: low});
  const changed = await listMedia();
  assert.equal(changed.length, 1);
  assert.equal((await offerMedia(changed[0])).ok, true);
  assert.equal(messages.at(-1).url, low);
  assert.equal(messages.at(-1).hls_audio_url, sound);

  tabUpdatedListener(7, {status: "loading"});
  await mediaListener(response);
  const oldFrameRequest = {...response, frameId: 3, requestId: "late-old-frame",
    documentUrl: "https://example.invalid/player#old",
    url: "https://example.invalid/old-frame.m3u8"};
  mediaRequestListener?.(oldFrameRequest);
  historyListener?.({tabId: 7, frameId: 3, url: "https://example.invalid/player#new"});
  await mediaListener(oldFrameRequest);
  assert.equal((await listMedia()).filter(row => row.frameId === 3).length, 0,
    "a response from the previous frame navigation must not create a media item");
  assert.equal((await listMedia()).length, 1,
    "subframe navigation must preserve captures in the top frame");
  granted = false;
  permissionRemovedListener({origins: ["https://example.invalid/*"]});
  assert.equal((await listMedia()).length, 0);
  assert.equal((await offerMedia(candidates[0])).ok, false);

  granted = true;
  await actionListener({url: "https://example.invalid/page"});
  cookieRows = [{name: "session", value: "pdf-fixture", httpOnly: true}];
  for (const [url, referer] of [
    ["https://elms.uiu.ac.bd/pluginfile.php/fixture/notes.pdf", "https://elms.uiu.ac.bd/course/fixture"],
    ["https://drive.google.com/uc?id=fixture", "https://drive.google.com/file/d/fixture/view"]
  ]) {
    await headerListener({url, requestHeaders: [
      {name: "Referer", value: referer},
      {name: "User-Agent", value: "Browser UA"},
      {name: "Authorization", value: "Bearer not-opted-in"}
    ]});
    const firstQuery = cookieQueries.length;
    await downloadListener({id: nextAutomaticId++, state: "in_progress", url,
      filename: "notes.pdf", mime: "application/pdf"});
    assert.equal(cookieQueries[firstQuery].url, url);
    assert.equal(messages.at(-1).url, url);
    assert.equal(messages.at(-1).cookie, "session=pdf-fixture");
    assert.equal(messages.at(-1).referer, referer);
    assert.equal(messages.at(-1).user_agent, "Browser UA");
    assert.equal(messages.at(-1).authorization, undefined);
  }
}

async function verifyOptions(directory, globalName) {
  const elements = {};
  for (const id of ["filters", "status", "save", "minSizeBytes", "extensionsAllow",
                    "extensionsDeny", "mimeAllow", "mimeDeny", "siteExclusions",
                    "verboseLogs"])
    elements[id] = {value: "", textContent: "", disabled: false, checked: false,
      children: [], listeners: {}, addEventListener(name, listener) {this.listeners[name] = listener;}};
  let submit;
  let saved;
  let failSave = false;
  elements.filters.addEventListener = (name, listener) => {
    assert.equal(name, "submit"); submit = listener;
  };
  const context = vm.createContext({TextEncoder, URL,
    document: {getElementById(id) { assert(elements[id], id); return elements[id]; }},
    [globalName]: {storage: {sync: {
      get() { return Promise.resolve({interceptionFilters: {minSizeBytes: 7,
          extensionsAllow: ["PDF"]}, siteExclusions: ["*.EXAMPLE.invalid"],
          verboseLogs: saved?.verboseLogs}); },
      set(value) { if (failSave) return Promise.reject(new Error("fixture quota failure"));
        saved = JSON.parse(JSON.stringify(value)); return Promise.resolve(); }
    }}}
  });
  vm.runInContext(fs.readFileSync(path.join(directory, "filters.js"), "utf8"), context);
  vm.runInContext(fs.readFileSync(path.join(directory, "options.js"), "utf8"), context);
  await new Promise(setImmediate);
  assert.equal(elements.minSizeBytes.value, "7");
  assert.equal(elements.extensionsAllow.value, "pdf");
  assert.equal(elements.save.disabled, false);
  assert.equal(elements.siteExclusions.value, "*.example.invalid");
  assert.equal(elements.verboseLogs.checked, false);
  elements.minSizeBytes.value = "128";
  elements.extensionsAllow.value = ".ZIP, zip, tar.gz";
  elements.mimeDeny.value = "VIDEO/*";
  elements.verboseLogs.checked = true;
  await submit({preventDefault() {}});
  assert.deepEqual(saved.interceptionFilters, {minSizeBytes: 128,
    extensionsAllow: ["zip", "tar.gz"], extensionsDeny: [],
    mimeAllow: [], mimeDeny: ["video/*"]});
  assert.deepEqual(saved.siteExclusions, ["*.example.invalid"]);
  assert.equal(saved.verboseLogs, true);
  assert.equal(context.cdmLog._enabled, true);
  const previous = saved;
  for (const invalid of ["", "-1", "1.5", "9007199254740992"]) {
    elements.minSizeBytes.value = invalid;
    await submit({preventDefault() {}});
    assert.equal(saved, previous);
    assert.match(elements.status.textContent, /whole number/);
  }
  elements.minSizeBytes.value = "0";
  elements.mimeDeny.value = "regex:.*";
  await submit({preventDefault() {}});
  assert.equal(saved, previous);
  assert.match(elements.status.textContent, /MIME/);
  elements.mimeDeny.value = "";
  failSave = true;
  await submit({preventDefault() {}});
  assert.match(elements.status.textContent, /quota failure/);
  assert.equal(elements.save.disabled, false);
  failSave = false;
  await submit({preventDefault() {}});
  assert(!Object.hasOwn(saved, "mediaDetection"));
  const filters = context.CdmFilters;
  assert.equal(filters.mediaKind("https://example.invalid/part.m4s", "video/mp4"), "");
  assert.equal(filters.mediaKind("https://example.invalid/segment.ts", "video/mp2t"), "");
  assert.equal(filters.mediaKind("https://example.invalid/segment", "application/octet-stream", "part.ts"), "");
  assert.equal(filters.mediaKind("https://example.invalid/segment", "application/iso.segment", "", "video"), "");
  assert.equal(filters.mediaKind("https://example.invalid/list.m3u", "audio/x-mpegurl"), "hls");
  assert.equal(filters.playbackFragment("https://example.invalid/short.mp4",
    "video", 200, [{name: "Content-Length", value: "8192"}], false), false);
  assert.equal(filters.mediaKind("https://example.invalid/file.MPD?q=1"), "dash");
  assert.equal(filters.mediaKind("https://example.invalid/live", "audio/mpegurl"), "hls");
  assert.equal(filters.mediaKind("https://example.invalid/opaque", "application/octet-stream", "", "audio"), "audio");
  assert.equal(filters.mediaKind("https://example.invalid/listen", "audio/ogg"), "audio");
  assert.equal(filters.mediaKind("https://example.invalid/opaque", "application/octet-stream", "Song.flac"), "audio");
  assert.equal(filters.mediaKind("https://example.invalid/error.mp4", "text/html"), "");
  const rangedVideo = [{name: "Content-Range", value: "bytes 0-999/2000000"}];
  assert.equal(filters.playbackFragment("https://example.invalid/movie.mp4",
    "video", 206, rangedVideo, false), false,
    "ordinary range-based video playback must remain downloadable");
  assert.equal(filters.mediaSize("video", 206, rangedVideo), 2000000);
  assert.equal(filters.playbackFragment("https://example.invalid/movie.mp4?range=0-999",
    "video", 206, rangedVideo, false), true);
  assert.equal(filters.playbackFragment("https://example.invalid/movie.mp4",
    "video", 206, rangedVideo, true), true,
    "a manifest's fragments must stay hidden");

  assert.equal(filters.mediaKind("https://example.invalid/video", "Video/MP4; charset=x"), "video");
  assert.equal(filters.mediaKind("https://example.invalid/videoplayback",
    "application/vnd.yt-ump"), "");
  assert.equal(filters.mediaKind("https://example.invalid/page", "text/html"), "");
  assert.equal(filters.mediaKind("data:video/mp4,fixture", "video/mp4"), "");
  assert.throws(() => filters.normalize({extensionsAllow: Array(65).fill("zip")}), /64/);
  assert.throws(() => filters.normalize({mimeAllow: [3]}), /text/);
  assert.throws(() => filters.normalize({extensionsDeny: ["*"]}), /extension/);
  assert.throws(() => filters.normalize({mimeDeny: ["x".repeat(129) + "/pdf"]}), /too long/);
  assert.equal(filters.reason({url: "https://example.invalid/a", mime: "text/plain"},
    filters.normalize({mimeAllow: ["*/*"]})), "");
  assert.throws(() => filters.normalizeSites(["https://example.invalid"]), /hostname/);
  assert.throws(() => filters.normalizeSites(["a".repeat(64) + ".invalid"]), /hostname/);
  assert.throws(() => filters.normalizeSites(Array(65).fill("example.invalid")), /64/);
  assert.equal(filters.excluded("https://EXAMPLE.invalid.:443/file",
    filters.normalizeSites(["*.example.invalid"])), true);
  assert.notEqual(filters.reason({url: "https://example.invalid/a"},
    filters.normalize({mimeAllow: ["*/*"]})), "");
}

async function verifySessionPopup(directory, globalName) {
  const elements = new Map();
  const element = id => {
    if (!elements.has(id)) elements.set(id, {
      listeners: {}, classList: {toggle() {}}, replaceChildren() {},
      addEventListener(name, listener) { this.listeners[name] = listener; }
    });
    return elements.get(id);
  };
  let granted = true, allow = false, userGesture = false;
  let onAdded, onRemoved;
  const requests = [];
  function allSites({origins, permissions}) {
    assert.deepEqual(Array.from(origins), ["<all_urls>"]);
    assert.equal(permissions, undefined);
  }
  const api = {
    runtime: {sendMessage(message) {
      return Promise.resolve(message.type === "cdm_popup_site" ? {origin: ""} : []);
    }},
    permissions: {
      async contains(details) { allSites(details); return granted; },
      async request(details) {
        assert(userGesture, "permission requests must start in the click handler");
        allSites(details);
        requests.push(details);
        if (allow) {
          granted = true;
          await onAdded();
        }
        return allow;
      },
      async remove(details) {
        allSites(details);
        granted = false;
        await onRemoved();
        return true;
      },
      onAdded: {addListener(listener) { onAdded = listener; }},
      onRemoved: {addListener(listener) { onRemoved = listener; }}
    }
  };
  const sandbox = vm.createContext({[globalName]: api, document: {getElementById: element}});
  for (const file of ["session_sharing.js", "popup.js"])
    vm.runInContext(fs.readFileSync(path.join(directory, file), "utf8"), sandbox);
  const button = element("session");
  async function click() {
    userGesture = true;
    const operation = button.listeners.click();
    userGesture = false;
    await operation;
  }
  await new Promise(setImmediate);
  assert.equal(button.hidden, true, "existing browser permission enables sharing");
  assert.equal(requests.length, 0);
  granted = false;
  await onRemoved();
  assert.equal(button.hidden, false);
  await click();
  assert.equal(button.hidden, false);
  allow = true;
  await click();
  assert.equal(button.hidden, true);
  assert.equal(requests.length, 2);
}

async function verifyEarlyInterception(directory) {
  let earlyListener, createdListener, nativeListener, actionListener, permissionRemoved, observeHeaders;
  let updateTab, updateFragment, beforeRequest, receiveHeaders;
  const order = [], offers = [], erased = [], restored = [];
  const session = {}, local = {}, warnings = [], errors = [];
  let globalPermission = false;
  let cookieReads = 0, suggests = 0;
  const port = {
    postMessage(message) {
      if (message.type === "download_offer") {
        offers.push(message);
        order.push("offer");
      }
    },
    onMessage: {addListener(listener) { nativeListener = listener; }},
    onDisconnect: {addListener() {}}
  };
  const api = {
    action: {setTitle() {}, setBadgeText() {}, setBadgeBackgroundColor() {},
      onClicked: {addListener(listener) { actionListener = listener; }}},
    downloads: {
      onCreated: {addListener(listener) { createdListener = listener; }},
      onDeterminingFilename: {addListener(listener) { earlyListener = listener; }},
      cancel(id) { order.push(`cancel:${id}`); return Promise.resolve(); },
      erase(query) { erased.push(query.id); return Promise.resolve(); },
      download(options) { restored.push(options); return Promise.resolve(99); }
    },
    cookies: {getAll({url, partitionKey}) {
      cookieReads++;
      order.push("cookies");
      const site = new URL(url);
      if (site.pathname.endsWith("/notes.pdf") && partitionKey)
        throw new Error("Partition query unavailable");
      if (partitionKey) return Promise.resolve([]);
      const value = site.hostname === "drive.google.com" ? "drive-fixture-cookie" :
        site.pathname.endsWith("/notes.pdf") ? "fixture-cookie" : "";
      return Promise.resolve(value ? [{name: "session", value, httpOnly: true}] : []);
    }},
    storage: {sync: {get() {
      return Promise.resolve({authorizationOrigins: ["https://example.invalid"]});
    }, set() { return Promise.resolve(); }},
      local: {
        get(key) { return Promise.resolve({[key]: local[key]}); },
        set(values) { Object.assign(local, values); return Promise.resolve(); }
      }, session: {
        get(key) { return Promise.resolve({[key]: session[key]}); },
        set(values) { Object.assign(session, values); return Promise.resolve(); }
      },
      onChanged: {addListener() {}}},
    runtime: {connectNative() { return port; },
      getManifest() { return {version: "test"}; },
      getURL: name => `extension://cdm/${name}`,
      onInstalled: {addListener() {}}, onMessage: {addListener() {}}},
    permissions: {request(details) {
      assert.deepEqual(Array.from(details.origins), ["<all_urls>"]);
      globalPermission = true;
      return Promise.resolve(true);
    }, contains() { return Promise.resolve(globalPermission); },
    remove() { globalPermission = false; return Promise.resolve(true); },
      onAdded: {addListener() {}}, onRemoved: {addListener(listener) { permissionRemoved = listener; }}},
    contextMenus: {onClicked: {addListener() {}}},
    scripting: {getRegisteredContentScripts() { return Promise.resolve([]); },
      registerContentScripts() { return Promise.resolve(); },
      unregisterContentScripts() { return Promise.resolve(); },
      executeScript() { return Promise.resolve([]); }},
    tabs: {onUpdated: {addListener(listener) { updateTab = listener; }}},
    webNavigation: {
      onCommitted: {addListener() {}},
      onReferenceFragmentUpdated: {addListener(listener) { updateFragment = listener; }}
    },
    webRequest: {
      onBeforeRequest: {addListener(listener, _, options) {
        if (!options?.includes("requestBody")) beforeRequest = listener;
      }},
      onHeadersReceived: {addListener(listener) { receiveHeaders = listener; }},
      onSendHeaders: {addListener(listener) { observeHeaders = listener; }}
    }
  };
  function startWorker() {
    const sandbox = vm.createContext({chrome: api, URL, TextEncoder,
      navigator: {userAgent: "Fixture Chromium"},
      console: {...console, warn: (...args) => warnings.push(args), error: (...args) => errors.push(args)},
      crypto: {randomUUID: () => "early-request"},
      importScripts(...names) {
        for (const name of names)
          vm.runInContext(fs.readFileSync(path.join(directory, name), "utf8"), sandbox);
      }});
    runBackground(directory, sandbox);
  }
  startWorker();
  assert.equal(typeof earlyListener, "function");
  assert.equal(typeof createdListener, "function");
  await actionListener({url: "https://example.invalid/page"});
  const first = {id: 7, state: "in_progress", url: "https://example.invalid/early.zip",
    filename: "early.zip", totalBytes: 100};
  assert.equal(earlyListener(first, () => { suggests++; }), false);
  assert.equal(suggests, 1);
  assert.equal(order[0], "cancel:7");
  assert.equal(cookieReads, 0, "early cancel must precede all cookie/header work");
  await new Promise(setImmediate);
  await new Promise(setImmediate);
  assert.equal(offers.length, 1);
  assert(order.indexOf("cancel:7") < order.indexOf("cookies"));
  nativeListener({type: "offer_registered", request_id: "early-request", offer_id: 1});
  assert.deepEqual(erased, [7]);
  await createdListener(first);
  assert.equal(offers.length, 1, "onCreated must not duplicate early interception");
  const second = {id: 8, state: "in_progress", url: "https://example.invalid/rejected.zip",
    filename: "rejected.zip", totalBytes: 100};
  earlyListener(second, () => {});
  await new Promise(setImmediate);
  await new Promise(setImmediate);
  assert.equal(offers.length, 2);
  nativeListener({type: "error", request_id: "early-request", error: "rejected"});
  assert.equal(restored.length, 1);
  assert.equal(restored[0].url, second.url);
  assert.equal(erased.length, 1, "a rejected offer must not erase the browser entry");

  // A PDF viewer save can wake a new worker without an observable request.
  // The still-authorized origin must get a fresh cookie read in that worker.
  startWorker();
  const pdf = {id: 9, state: "in_progress", url: "https://elms.uiu.ac.bd/pluginfile.php/fixture/notes.pdf",
    filename: "notes.pdf", mime: "application/pdf", referrer: "https://elms.uiu.ac.bd/course/fixture"};
  await createdListener(pdf);
  assert.equal(offers.at(-1).cookie, "session=fixture-cookie",
    "the new worker dropped the user's global session opt-in");
  assert.equal(offers.at(-1).referer, pdf.referrer);
  assert.equal(offers.at(-1).user_agent, "Fixture Chromium");
  assert.equal(offers.at(-1).authorization, undefined);
  assert(!JSON.stringify(session).includes("fixture-cookie"));

  errors.length = 0;
  nativeListener({type: "offer_state", request_id: "early-request", state: "error"});
  assert.equal(restored.length, 2);
  assert.equal(errors.length, 0, "a daemon download failure is not an extension error");
  assert(warnings.some(args => args.includes("The cdm download failed")));

  const drivePdf = {...pdf, id: 13, url: "https://drive.google.com/uc?id=fixture",
    referrer: "https://drive.google.com/file/d/fixture/view"};
  await createdListener(drivePdf);
  assert.equal(offers.at(-1).url, drivePdf.url);
  assert.equal(offers.at(-1).cookie, "session=drive-fixture-cookie");
  assert.equal(offers.at(-1).referer, drivePdf.referrer);
  assert.equal(offers.at(-1).user_agent, "Fixture Chromium");
  assert.equal(offers.at(-1).authorization, undefined);

  const unnamed = {...drivePdf, id: 17, filename: "download", finalUrl: "https://drive.usercontent.google.com/download?id=17"};
  const countBefore = offers.length;
  await createdListener(unnamed);
  assert.equal(offers.length, countBefore);
  earlyListener({...unnamed, filename: "Lecture notes.pdf"}, () => {});
  await new Promise(setImmediate);
  assert.equal(offers.length, countBefore + 1);
  assert.equal(offers.at(-1).filename, "Lecture notes.pdf");

  const observedPdf = {...pdf, id: 10, url: "https://example.invalid/pluginfile.php/second/notes.pdf"};
  await observeHeaders({url: observedPdf.url, requestHeaders: [
    {name: "Authorization", value: "Bearer observed-pdf-fixture"},
    {name: "Origin", value: "https://example.invalid"},
    {name: "User-Agent", value: "Observed browser UA"}
  ]});
  await createdListener(observedPdf);
  assert.equal(offers.at(-1).url, observedPdf.url);
  assert.equal(offers.at(-1).authorization, "Bearer observed-pdf-fixture");
  assert.equal(offers.at(-1).origin, "https://example.invalid");
  assert.equal(offers.at(-1).user_agent, "Observed browser UA");
  assert(!JSON.stringify(session).includes("observed-pdf-fixture"));

  globalPermission = false;
  permissionRemoved({origins: ["<all_urls>"]});
  await new Promise(setImmediate);
  startWorker();
  await createdListener({...pdf, id: 11});
  assert.equal(offers.at(-1).cookie, undefined, "revocation must survive a worker restart");

  const page = "http://127.0.0.1:8765/";
  const token = "refresh-9961aff83c1d3106-";
  const capture = {id: 30, url: page + "refresh-test.bin?token=new",
    state: "in_progress", totalBytes: 128};
  // The address bar (including a pasted URL) can report the fragment through
  // tabs.onUpdated even when webNavigation.onCommitted is available.
  updateTab(73, {url: page + "#cdm-refresh=" + token});
  await new Promise(setImmediate);
  startWorker();
  // The first request wakes the worker before session storage has resolved.
  const request = {requestId: "refresh-click", url: capture.url, tabId: 73,
    frameId: 0, method: "GET"};
  beforeRequest(request);
  await receiveHeaders({...request, statusCode: 200, responseHeaders: []});
  const beforeCapture = offers.length;
  await createdListener(capture);
  earlyListener({...capture, filename: "refresh-test.bin"}, () => {});
  assert.equal(offers.length, beforeCapture + 1);
  assert.equal(offers.at(-1).request_id, token + "early-request");
  assert.equal(order.filter(step => step === "cancel:30").length, 1);

  // A duplicate navigation notification on wake must not re-arm a used token.
  await new Promise(setImmediate);
  startWorker();
  updateFragment({tabId: 73, frameId: 0, url: page + "#cdm-refresh=" + token});
  const ordinary = {...capture, id: 31, filename: "refresh-test.bin"};
  beforeRequest({...request, requestId: "later-click"});
  await createdListener(ordinary);
  assert.equal(offers.at(-1).request_id, "early-request");

  // A fragment-only navigation can arm a new token without a page load.
  const nextToken = "refresh-0123456789abcdef-";
  updateFragment({tabId: 73, frameId: 0, url: page + "#cdm-refresh=" + nextToken});
  const nextCapture = {...capture, id: 32, url: capture.url + "er", filename: "refresh-test.bin"};
  beforeRequest({...request, requestId: "second-refresh", url: nextCapture.url});
  const beforeEarly = offers.length;
  earlyListener(nextCapture, () => {});
  await createdListener(nextCapture);
  await new Promise(setImmediate);
  assert.equal(offers.length, beforeEarly + 1);
  assert.equal(offers.at(-1).request_id, nextToken + "early-request");
}

async function verifyWithUnavailableWebRequest(directory, globalName) {
  let downloadListener;
  let permissionListener;
  let headerRegistrations = 0;
  let mediaRegistrations = 0;
  const sent = [];
  const canceled = [];
  const port = {
    postMessage(message) { sent.push(message); },
    onMessage: {addListener() {}}, onDisconnect: {addListener() {}}
  };
  const api = {
    action: {setTitle() {}, setBadgeText() {}, setBadgeBackgroundColor() {},
      onClicked: {addListener() {}}},
    downloads: {onCreated: {addListener(listener) { downloadListener = listener; }},
      cancel(id) { canceled.push(id); return Promise.resolve(); }},
    storage: {sync: {get() { return Promise.resolve({}); }},
      onChanged: {addListener() {}}},
    runtime: {connectNative() { return port; },
      onInstalled: {addListener() {}}, onMessage: {addListener() {}}},
    permissions: {onAdded: {addListener(listener) { permissionListener = listener; }}},
    contextMenus: {onClicked: {addListener() {}}}
  };
  const sandbox = vm.createContext({[globalName]: api, URL, TextEncoder, console,
    crypto: {randomUUID() { return "optional-api-fixture"; }},
    importScripts(...names) {
      for (const name of names)
        vm.runInContext(fs.readFileSync(path.join(directory, name), "utf8"), sandbox);
    }});
  runBackground(directory, sandbox);
  assert.equal(typeof downloadListener, "function",
    "automatic downloads must register when the webRequest API is unavailable");
  await downloadListener({id: 42, state: "in_progress",
    url: "https://example.invalid/test.zip", totalBytes: 100});
  assert.deepEqual(canceled, [42]);
  assert.equal(sent.at(-1).type, "download_offer");
  assert.equal(typeof permissionListener, "function");
  api.webRequest = {
    onSendHeaders: {addListener() { headerRegistrations++; }},
    onHeadersReceived: {addListener() { mediaRegistrations++; }}
  };
  permissionListener({permissions: ["webRequest"]});
  permissionListener({permissions: ["webRequest"]});
  assert.equal(headerRegistrations, 1);
  assert.equal(mediaRegistrations, 1);
}

async function verifyYouTubeProbe(directory) {
  const script = path.join(directory, "youtube_probe.js");
  const response = {videoDetails: {videoId: "fixture123", title: "Fixture / video",
    isLive: false}, playabilityStatus: {status: "OK"}, streamingData: {formats: [
    {itag: 18, qualityLabel: "360p", mimeType: 'video/mp4; codecs="avc1, mp4a"',
      audioQuality: "AUDIO_QUALITY_MEDIUM", contentLength: "2048",
      url: "https://media.example.invalid/videoplayback?token=fixture"},
    {itag: 22, qualityLabel: "720p", mimeType: "video/mp4",
      audioQuality: "AUDIO_QUALITY_MEDIUM", signatureCipher: "s=encrypted"},
    {itag: 137, qualityLabel: "1080p", mimeType: "video/mp4",
      url: "https://media.example.invalid/video-only"}
  ]}};
  const webFormats = response.streamingData.formats;
  response.streamingData.formats = []; // Current watch pages can expose SABR only.
  const calls = [];
  let rejectAndroid = false;
  const sandbox = vm.createContext({
    location: {href: "https://www.youtube.com/watch?v=fixture123"},
    document: {getElementById: () => ({getPlayerResponse: () => response})},
    ytcfg: {get: key => key === "INNERTUBE_API_KEY" ? "synthetic-key" : ""},
    fetch: async (url, options) => {
      calls.push({url, options});
      if (rejectAndroid) throw new Error("fixture unavailable");
      return {ok: true, json: async () => ({videoDetails: response.videoDetails,
        playabilityStatus: {status: "OK"},
        playerConfig: {mediaCommonConfig: {mediaUstreamerRequestConfig:
          {videoPlaybackUstreamerConfig: "AQID"}}},
        streamingData: {serverAbrStreamingUrl:
          "https://media.example.invalid/sabr?token=fixture",
          formats: [{itag: 18, qualityLabel: "360p",
          mimeType: 'video/mp4; codecs="avc1, mp4a"',
          audioQuality: "AUDIO_QUALITY_MEDIUM", contentLength: "2048",
          url: "https://media.example.invalid/android-direct?token=fixture"}],
          adaptiveFormats: [{itag: 140, mimeType: "audio/mp4", contentLength: "100"},
            {itag: 401, height: 2160, qualityLabel: "2160p",
              mimeType: "video/mp4", contentLength: "4000"},
            {itag: 160, height: 144, qualityLabel: "144p",
              mimeType: "video/mp4", contentLength: "500"}]}})};
    },
    AbortController, clearTimeout, setTimeout, URL
  });
  vm.runInContext(fs.readFileSync(script, "utf8"), sandbox);
  const injectedProbe = vm.runInContext(
    `(${sandbox.CdmYouTubeProbe.pageProbe.toString()})`, sandbox);
  assert.equal(typeof injectedProbe, "function",
    "browser scripting must be able to deserialize the injected function");
  const result = await sandbox.CdmYouTubeProbe.pageProbe();
  assert.equal(result.videoId, "fixture123");
  assert.equal(result.title, "Fixture / video");
  assert.equal(result.formats.length, 3);
  assert.equal(result.formats[0].quality, "2160p");
  assert.equal(result.formats[0].adaptive, true);
  assert.equal(result.formats[0].totalBytes, 4100);
  assert.equal(result.formats[1].quality, "360p");
  assert.equal(result.formats[1].url,
    "https://media.example.invalid/android-direct?token=fixture");
  assert.equal(calls.length, 1);
  assert.equal(new URL(calls[0].url).pathname, "/youtubei/v1/player");
  assert.equal(calls[0].options.credentials, "omit");
  assert.equal(JSON.parse(calls[0].options.body).context.client.clientName,
    "ANDROID");
  response.streamingData.formats = webFormats;
  rejectAndroid = true;
  assert.equal((await sandbox.CdmYouTubeProbe.pageProbe()).formats[0].url,
    "https://media.example.invalid/videoplayback?token=fixture");
  response.streamingData.adaptiveFormats = [
    {itag: 251, mimeType: "audio/webm", averageBitrate: 80000, approxDurationMs: "2000"},
    {itag: 140, mimeType: "audio/mp4", contentLength: "25000"},
    {itag: 137, height: 1080, qualityLabel: "1080p", mimeType: "video/mp4",
      averageBitrate: 2000000, approxDurationMs: "2000"},
    {itag: 399, height: 1080, qualityLabel: "1080p HDR", mimeType: "video/mp4",
      approxDurationMs: "2000"}];
  const webAdaptive = await sandbox.CdmYouTubeProbe.pageProbe();
  assert.equal(webAdaptive.formats[0].quality, "1080p",
    "use page adaptive metadata when Android probing fails and config is only in playback requests");
  assert.equal(webAdaptive.formats[0].totalBytes, 0, "an estimate is not the advertised length");
  assert.equal(webAdaptive.formats[0].videoBytes, 500000);
  assert.equal(webAdaptive.formats[1].videoBytes, 0, "duration alone is insufficient");
  assert.equal(new Map(webAdaptive.audioSizes).get(251), 20000);
  assert.equal(new Map(webAdaptive.audioSizes).get(140), 25000);
  response.videoDetails.videoId = "staleVideo";
  assert.equal((await sandbox.CdmYouTubeProbe.pageProbe()).formats.length, 0,
    "SPA navigation must not offer formats for the previous video");
  assert.equal(calls.length, 2, "page adaptive metadata must not wait for a network probe");
}

const [chromiumDir, firefoxDir] = process.argv.slice(2);
for (const directory of [chromiumDir, firefoxDir]) {
  const manifest = readManifest(directory);
  assert(manifest.permissions.includes("activeTab"));
  assert(manifest.permissions.includes("contextMenus"));
  assert(manifest.permissions.includes("storage"));
  assert(manifest.permissions.includes("scripting"));
  assert.equal(manifest.options_ui.page, "options.html");
  assert.equal(manifest.action.default_popup, "popup.html");
  for (const name of ["popup.html", "popup.js", "popup.css", "media_manifest.js"])
    assert(fs.existsSync(path.join(directory, name)), name);
  assert(fs.readFileSync(path.join(directory, "options.html"), "utf8")
    .includes('id="verboseLogs"'));
  assert(fs.readFileSync(path.join(directory, "filters.js"), "utf8")
    .includes("globalThis.cdmLog"));
  assert(manifest.permissions.includes("webRequest"));
  assert(manifest.permissions.includes("cookies"));
  assert.deepEqual(manifest.host_permissions, ["<all_urls>"]);
  assert.equal(manifest.content_scripts, undefined);
  assert.equal(manifest.commands, undefined);
  for (const name of ["media_overlay.js", "media_pill.js", "media_pill_policy.js"])
    assert(!fs.existsSync(path.join(directory, name)), name);
}
Promise.all([
  verify(chromiumDir, "chrome", "chromium"),
  verify(firefoxDir, "browser", "firefox"),
  verifyEarlyInterception(chromiumDir),
  verifyWithUnavailableWebRequest(chromiumDir, "chrome"),
  verifyWithUnavailableWebRequest(firefoxDir, "browser"),
  verifyOptions(chromiumDir, "chrome"),
  verifyOptions(firefoxDir, "browser"),
  verifySessionPopup(chromiumDir, "chrome"),
  verifySessionPopup(firefoxDir, "browser"),
  verifyYouTubeProbe(chromiumDir),
  verifyYouTubeProbe(firefoxDir)
]).catch(error => { console.error(error); process.exitCode = 1; });
