# Firefox extension

Load this directory as a temporary extension for development. Its stable Gecko
ID is `browser@cdm.local`; register the native host with
`cdm browser install --firefox --id browser@cdm.local`.

Firefox uses `downloads.onCreated` for interception. The extension cancels
before cookie/header lookup, erases accepted handoffs, and restores a rejected
native offer once. Partial files created before cancellation are not guaranteed
to be removed. Header observation tries `extraHeaders` and explicitly falls back
to `requestHeaders` on Firefox builds that reject it. Container cookie stores
are correlated when the browser exposes `cookieStoreId`.

The toolbar popup matches Chromium: detected media/track choices and per-site
Ask/Always/Never policy, with the daemon queue staying in cdm. Enable **Allow CDM to access download session** to include cookies and request context.
Authorization headers require separate consent for each site.
POST bodies, Blob/data URLs, and browser-internal pages remain unsupported.
Secrets stay in memory and never enter extension storage. Temporary add-ons are
removed on restart; a persistent installation requires a signed package.
