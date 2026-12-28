# Chromium extension

Load this directory as an unpacked extension in Chrome or Chromium. Copy its ID
from the browser's extension page and register the native host with
`cdm browser install --chrome --id <extension-id>` or `--chromium`.

Chromium uses `downloads.onDeterminingFilename` for early interception, with
`onCreated` as fallback. The extension cancels before cookie/header lookup,
erases accepted handoffs, and restores a rejected native offer once. Partial
files created before cancellation are not guaranteed to be removed.

The toolbar popup shows detected media and track choices plus per-site
Ask/Always/Never policy; the daemon queue stays in cdm. Enable **Allow CDM to access download session** to include cookies and request context.
Authorization headers require separate consent for each site.
POST bodies, Blob/data URLs, and browser-internal pages remain unsupported.
Secrets stay in memory and never enter extension storage. Inspect the extension
service-worker console if a red `!` reports a native-host or download error.
