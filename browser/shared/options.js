const api = typeof browser !== "undefined" ? browser : chrome;
const form = document.getElementById("filters");
const status = document.getElementById("status");
const save = document.getElementById("save");
let loaded = false; // Options document owns this state.
save.disabled = true;
api.storage.sync.get(["interceptionFilters", "siteExclusions", "verboseLogs"]).then(stored => {
  const filters = CdmFilters.normalize(stored.interceptionFilters);
  document.getElementById("minSizeBytes").value = String(filters.minSizeBytes);
  for (const key of CdmFilters.keys)
    document.getElementById(key).value = filters[key].join(", ");
  document.getElementById("siteExclusions").value = CdmFilters.normalizeSites(stored.siteExclusions).join(", ");
  document.getElementById("verboseLogs").checked = stored.verboseLogs === true;
  cdmLog.setEnabled(stored.verboseLogs);
  loaded = true;
  save.disabled = false;
}).catch(() => { status.textContent = "Could not load saved filters or exclusions. Reopen this page to retry."; });
form.addEventListener("submit", async event => {
  event.preventDefault();
  if (!loaded) return;
  try {
    const size = document.getElementById("minSizeBytes").value;
    if (!/^\d+$/.test(size)) throw new Error("Enter a nonnegative whole number of bytes");
    const input = {minSizeBytes: Number(size)};
    for (const key of CdmFilters.keys)
      input[key] = document.getElementById(key).value.split(",").map(s => s.trim()).filter(Boolean);
    const filters = CdmFilters.normalize(input);
    const siteExclusions = CdmFilters.normalizeSites(document.getElementById("siteExclusions").value
      .split(",").map(s => s.trim()).filter(Boolean));
    save.disabled = true;
    const verboseLogs = document.getElementById("verboseLogs").checked;
    await api.storage.sync.set({interceptionFilters: filters, siteExclusions, verboseLogs});
    cdmLog.setEnabled(verboseLogs);
    await refreshMedia();
    status.textContent = "Filters and exclusions saved. Explicit menu choices bypass them.";
  } catch (error) {
    status.textContent = error.message || "Could not save filters";
  } finally { save.disabled = false; }
});

const mediaList = document.getElementById("mediaCandidates");
const mediaStatus = document.getElementById("mediaStatus");
const mediaOffer = document.getElementById("mediaOffer");
let mediaChoices = [];
async function refreshMedia() {
  mediaOffer.disabled = true;
  mediaList.replaceChildren();
  mediaChoices = [];
  try {
    const candidates = await api.runtime.sendMessage({type: "cdm_media_list", inspect: true});
    if (!Array.isArray(candidates) || candidates.length > 64)
      throw new Error("Could not load detected media");
    for (const candidate of candidates) {
      if (candidate.supported === false) continue;
      const streaming = ["hls", "dash"].includes(candidate.kind);
      const title = streaming ? candidate.title || "Streaming video" :
        candidate.filename || "Detected media";
      const quality = candidate.quality ? ` · ${candidate.quality}` : "";
      const option = document.createElement("option");
      option.value = String(mediaChoices.length);
      option.textContent = `Tab ${candidate.tabId} · ${title}${quality}`;
      mediaChoices.push(candidate.id);
      mediaList.appendChild(option);
    }
    mediaOffer.disabled = mediaChoices.length === 0;
    mediaStatus.textContent = mediaChoices.length ? "Select a download to review in cdm."
        : "Play audio or video to detect downloadable media.";
  } catch (_) {
    mediaStatus.textContent = "Could not load detected media. Reopen this page to retry.";
  }
}
document.getElementById("mediaRefresh").addEventListener("click", refreshMedia);
mediaOffer.addEventListener("click", async () => {
  const id = mediaList.value && mediaChoices[Number(mediaList.value)];
  if (!id) return;
  mediaOffer.disabled = true;
  try {
    const result = await api.runtime.sendMessage({type: "cdm_media_offer", id});
    if (!result?.ok) throw new Error("Candidate expired or could not be offered");
    await refreshMedia();
    mediaStatus.textContent = "Offered to cdm. Review its confirmation popup.";
  } catch (_) {
    mediaOffer.disabled = false;
    mediaStatus.textContent = "Could not offer media. Refresh and try again.";
  }
});
