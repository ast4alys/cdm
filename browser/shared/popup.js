const api = typeof browser !== "undefined" ? browser : chrome;
const mediaNode = document.getElementById("media");
const sessionButton = document.getElementById("session");
let sessionUpdating = false;
let sessionRead = 0;
let media = [];
const send = message => api.runtime.sendMessage(message);
const bytes = value => !Number.isSafeInteger(value) || value <= 0 ? "unknown" :
  value >= 1048576 ? `${(value / 1048576).toFixed(1)} MB` : `${(value / 1024).toFixed(1)} KB`;
function element(tag, className, value) {
  const node = document.createElement(tag);
  if (className) node.className = className;
  if (value !== undefined) node.textContent = String(value);
  return node;
}
function button(label, action, primary = false) {
  const node = element("button", primary ? "primary" : "", label);
  node.type = "button";
  node.addEventListener("click", action);
  return node;
}
function status(message, error = false) {
  const node = document.getElementById("status");
  node.textContent = message;
  node.classList.toggle("error", error);
}
function renderMedia() {
  mediaNode.replaceChildren();
  document.getElementById("media-empty").hidden = media.length > 0;
  for (const row of media) {
    const card = element("div", "row");
    const streaming = row.kind === "hls" || row.kind === "dash";
    card.appendChild(element("div", "row-title", streaming ? row.title || "Streaming video" :
      row.filename || "Detected media"));
    if (row.youtube) {
      card.appendChild(element("div", "row-meta", `video · ${row.quality || "Original quality"} · ${bytes(row.totalBytes)}`));
    } else if (row.totalBytes > 0) {
      card.appendChild(element("div", "row-meta", bytes(row.totalBytes)));
    }
    if (row.supported === false) {
      card.appendChild(element("div", "row-meta", row.reason || "This stream is unsupported."));
      mediaNode.appendChild(card);
      continue;
    }
    const actions = element("div", "actions");
    const tracks = row.tracks?.video || [];
    for (const track of tracks.length ? tracks : [{id: ""}]) {
      const quality = track.quality || row.quality;
      const label = row.youtube ? "Download" : quality ? `Download ${quality}` :
        streaming ? "Download video" : "Download";
      const download = button(label, async () => {
        download.disabled = true;
        try {
          const result = await send({type: "cdm_popup_media_offer", id: row.id,
            frameId: row.frameId || 0, ...(track.id ? {selection: {video: track.id}} : {})});
          if (!result?.ok) {
            status(result?.refreshRequired ? "Keep the video playing and try again." : "This media could not be offered.", true);
          } else {
            status("Review the offer in cdm.");
            if (row.youtube) card.remove();
          }
        } catch (_) {
          status("This media could not be offered.", true);
        } finally { download.disabled = false; }
      }, true);
      actions.appendChild(download);
    }
    card.appendChild(actions);
    mediaNode.appendChild(card);
  }
}
async function refreshMedia(refresh = false) {
  media = await send({type: "cdm_popup_media", refresh}) || [];
  renderMedia();
}
async function refreshSite() {
  const site = await send({type: "cdm_popup_site"});
  document.getElementById("origin").textContent = site?.origin || "No HTTP site selected";
  document.getElementById("site-mode").value = site?.mode || "ask";
  document.getElementById("authorization").checked = site?.authorization === true;
  for (const id of ["site-mode", "authorization"])
    document.getElementById(id).disabled = !site?.origin;
}
async function refreshSession() {
  const read = ++sessionRead;
  const enabled = await CdmSessionSharing.enabled(api);
  if (!sessionUpdating && read === sessionRead) {
    sessionButton.hidden = enabled;
    sessionButton.disabled = false;
  }
}
document.getElementById("refresh-media").addEventListener("click", () => refreshMedia(true));
document.getElementById("options").addEventListener("click", () => api.runtime.openOptionsPage());
document.getElementById("site-mode").addEventListener("change", async event => {
  const result = await send({type: "cdm_popup_set_site_mode", mode: event.target.value});
  if (!result?.ok) status("Could not save the site mode.", true);
});
sessionButton.addEventListener("click", async () => {
  sessionUpdating = true;
  sessionButton.disabled = true;
  try {
    if (await CdmSessionSharing.request(api)) status("");
    else status("All-sites permission was not granted.", true);
  } catch (_) {
    status("Could not update browser session sharing.", true);
  } finally {
    sessionUpdating = false;
    await refreshSession();
  }
});
api.permissions.onAdded.addListener(refreshSession);
api.permissions.onRemoved.addListener(refreshSession);
document.getElementById("authorization").addEventListener("change", async event => {
  const result = await send({type: "cdm_popup_set_authorization", enabled: event.target.checked});
  if (!result?.ok) { event.target.checked = !event.target.checked; status("Authorization permission was not granted.", true); }
});
Promise.allSettled([refreshMedia(), refreshSite(), refreshSession()]);
