const repository = 'opu-hossain/cdm';
const releasesUrl = `https://github.com/${repository}/releases`;
const apiUrl = `https://api.github.com/repos/${repository}/releases`;

const packages = {
  appimage: { label: 'AppImage', button: 'Download .AppImage', pattern: /^cdm-.+-linux-(?:x86_64|amd64)\.AppImage$/ },
  deb: { label: 'DEB', button: 'Download .deb', pattern: /^cdm-.+-linux-(?:x86_64|amd64)\.deb$/ },
  rpm: { label: 'RPM', button: 'Download .rpm', pattern: /^cdm-.+-linux-(?:x86_64|amd64)\.rpm$/ },
  arch: { label: 'Arch package', button: 'Download .zst', pattern: /^cdm-.+-linux-(?:x86_64|amd64)\.pkg\.tar\.zst$/ },
  tar: { label: 'portable archive', button: 'Download .tar.gz', pattern: /^cdm-.+-linux-(?:x86_64|amd64)\.tar\.gz$/ },
};

function detectPlatform(browser, hints) {
  const agent = browser.userAgent.toLowerCase();
  const platform = (hints?.platform || browser.userAgentData?.platform || browser.platform || '').toLowerCase();
  const identity = `${platform} ${agent}`;
  if (hints?.mobile || browser.userAgentData?.mobile || /android|iphone|ipad|ipod|windows phone/.test(identity) ||
      (platform === 'macintel' && browser.maxTouchPoints > 1)) return { os: 'mobile' };
  if (/cros|chrome\s?os/.test(identity)) return { os: 'ChromeOS' };
  if (/windows|^win/.test(identity)) {
    const nonX64 = /\b(?:aarch64|arm\w*)\b/.test(identity) ||
      (hints?.architecture && hints.architecture !== 'x86') ||
      (hints?.bitness && hints.bitness !== '64');
    return { os: 'Windows', nonX64 };
  }
  if (/mac os|macos|^mac/.test(identity)) return { os: 'macOS' };
  if (!identity.includes('linux')) return { os: 'unknown' };

  const arch = hints?.architecture;
  const x86_64 = arch && hints.bitness ? arch === 'x86' && hints.bitness === '64' :
    (!arch || arch === 'x86') && /\b(?:x86_64|x64|amd64)\b/.test(identity) && !/\b(?:aarch64|arm\w*)\b/.test(identity);
  let format = 'appimage';
  if (/\b(?:ubuntu|debian|linux mint)\b/.test(agent)) format = 'deb';
  if (/\b(?:fedora|rhel|red hat)\b/.test(agent)) format = 'rpm';
  if (/\b(?:arch linux|archlinux)\b/.test(agent)) format = 'arch';
  return { os: 'Linux', x86_64, format };
}

async function clientPlatform() {
  try {
    const hints = await navigator.userAgentData?.getHighEntropyValues?.(['architecture', 'bitness']);
    return detectPlatform(navigator, hints);
  } catch {
    return detectPlatform(navigator);
  }
}

function assetFor(release, matches) {
  return release.assets.find((asset) => {
    if (asset?.state !== 'uploaded' || typeof asset.name !== 'string' || !matches(asset.name)) return false;
    const expected = `${releasesUrl}/download/${encodeURIComponent(release.tag_name)}/${encodeURIComponent(asset.name)}`;
    return asset.browser_download_url === expected;
  });
}

function readRelease(release) {
  if (release?.draft || typeof release?.tag_name !== 'string' ||
      !/^v\d+\.\d+\.\d+(?:-[a-z0-9.-]+)?$/i.test(release.tag_name) || !Array.isArray(release.assets)) return null;

  const assets = Object.fromEntries(Object.entries(packages).map(([format, pkg]) => [format,
    assetFor(release, (name) => pkg.pattern.test(name)),
  ]));
  const setup = assetFor(release, (name) => name === `cdm-${release.tag_name.slice(1)}-windows-x86_64-setup.exe`);
  if (!setup && !Object.values(assets).some(Boolean)) return null;
  return {
    tag: release.tag_name,
    url: `${releasesUrl}/tag/${release.tag_name}`,
    assets,
    setup,
    checksums: assetFor(release, (name) => name === 'SHA256SUMS.txt'),
  };
}

function selectReleases(entries) {
  const releases = Array.isArray(entries) ? entries.map(readRelease).filter(Boolean) : [];
  return {
    linux: releases.find((release) => Object.values(release.assets).some(Boolean)),
    windows: releases.find((release) => release.setup),
  };
}

async function loadRelease() {
  let live = {};
  try {
    const signal = AbortSignal.timeout(4500);
    const latest = await fetch(`${apiUrl}/latest`, { signal });
    if (latest.ok) live = selectReleases([await latest.json()]);
    if (!(live.linux && live.windows) && (latest.ok || latest.status === 404)) {
      const recent = await fetch(`${apiUrl}?per_page=10`, { signal });
      if (recent.ok) {
        const candidates = selectReleases(await recent.json());
        live.linux ??= candidates.linux;
        live.windows ??= candidates.windows;
      }
    }
  } catch { /* The snapshot can supply details when the API is unavailable. */ }
  if (live.linux && live.windows) return live;
  try {
    const snapshot = await fetch(new URL('release.json', import.meta.url), { signal: AbortSignal.timeout(2500) });
    if (snapshot.ok) {
      const candidates = selectReleases(await snapshot.json());
      live.linux ??= candidates.linux;
      live.windows ??= candidates.windows;
    }
  } catch { /* Keep any release already returned by the API. */ }
  return live;
}

function renderHero(platform, { linux, windows }) {
  const linuxLink = document.querySelector('#linux-download');
  const linuxLabel = document.querySelector('#linux-label');
  const windowsLink = document.querySelector('#windows-download');
  const windowsLabel = document.querySelector('#windows-label');
  const note = document.querySelector('#platform-note');
  const linuxIcon = linuxLink.querySelector('.download-icon');
  const windowsIcon = windowsLink.querySelector('.download-icon');

  linuxLink.href = '#downloads';
  windowsLink.href = '#downloads';
  linuxLabel.textContent = 'Download for Linux';
  windowsLabel.textContent = 'Download for Windows (.exe)';
  linuxIcon.textContent = '↘';
  windowsIcon.textContent = '↘';

  const isWindows = platform.os === 'Windows' && !platform.nonX64;
  const isLinux = platform.os === 'Linux' && platform.x86_64;

  if (linux) {
    const formats = isLinux ? [platform.format, 'appimage', 'tar'] : ['appimage', 'tar'];
    const format = formats.find((entry) => linux.assets[entry]);
    if (format) {
      linuxLink.href = linux.assets[format].browser_download_url;
      linuxLabel.textContent = isLinux ? packages[format].button : 'Download for Linux';
      linuxIcon.textContent = '↓';
    }
  }
  if (windows && !(platform.os === 'Windows' && platform.nonX64)) {
    windowsLink.href = windows.setup.browser_download_url;
    windowsIcon.textContent = '↓';
  }

  // Promote the detected platform's button while keeping the other ready.
  linuxLink.classList.toggle('primary', !isWindows);
  linuxLink.classList.toggle('secondary', isWindows);
  windowsLink.classList.toggle('primary', isWindows);
  windowsLink.classList.toggle('secondary', !isWindows);

  if (platform.os === 'Windows') {
    note.textContent = platform.nonX64
      ? 'Windows 11 x64 setup (.exe) · this device is not x64'
      : 'Windows 11 x64 · .exe installer';
  } else if (platform.os === 'Linux') {
    note.textContent = platform.x86_64
      ? 'Linux · x86-64'
      : 'Linux x86-64 packages · Windows 11 x64 (.exe)';
  } else if (platform.os === 'macOS') {
    note.textContent = 'Linux & Windows available · macOS planned';
  } else {
    note.textContent = 'Linux x86-64 · Windows 11 x64 (.exe)';
  }
}

function renderRelease(release, linux) {
  const status = document.querySelector('#release-status');
  if (!release) {
    status.textContent = 'Live release details are unavailable. Open GitHub Releases to find the packages.';
    return;
  }
  const version = document.querySelector('#release-version');
  version.textContent = `${release.tag} ↗`;
  version.href = release.url;
  document.querySelector('#release-notes').href = release.url;
  const checksums = document.querySelector('#checksums');
  checksums.href = release.checksums?.browser_download_url ?? release.url;
  if (release.checksums) checksums.textContent = 'SHA-256 checksums ↗';
  status.textContent = `${release.tag} packages download directly from GitHub.`;

  for (const row of document.querySelectorAll('[data-package]')) {
    const format = row.dataset.package;
    const asset = linux?.assets[format];
    const link = row.querySelector('a');
    if (!asset) {
      link.href = linux?.url ?? releasesUrl;
      row.querySelector('small').textContent = 'Unavailable in this release';
      continue;
    }
    link.href = asset.browser_download_url;
    link.setAttribute('aria-label', `${packages[format].button} for Linux x86-64`);
    const detail = row.querySelector('small');
    const base = detail.dataset.base ?? (detail.dataset.base = detail.textContent);
    const size = asset.size > 0 ? ` · ${(asset.size / 1024 ** 2).toFixed(1)} MiB` : '';
    detail.textContent = `${base}${size}`;
    link.textContent = `${packages[format].button} ↓`;
  }
}

function renderWindows(release) {
  const link = document.querySelector('#windows-setup');
  const detail = document.querySelector('#windows-detail');
  const status = document.querySelector('#windows-status');
  if (!release) {
    link.href = releasesUrl;
    link.textContent = 'Download .exe ↗';
    link.setAttribute('aria-label', 'Find the Windows 11 x64 installer (.exe) on GitHub');
    if (detail) detail.textContent = 'Installer .exe · Windows 11 x64 · unsigned';
    if (status) status.textContent = 'Available';
    return;
  }
  link.href = release.setup.browser_download_url;
  link.textContent = 'Download .exe ↓';
  link.setAttribute('aria-label', `Download ${release.setup.name} for Windows 11 x64`);
  if (detail) {
    const base = detail.dataset.base ?? (detail.dataset.base = detail.textContent);
    const size = release.setup.size > 0 ? ` · ${(release.setup.size / 1024 ** 2).toFixed(1)} MiB` : '';
    detail.textContent = `${base}${size}`;
  }
  if (status) status.textContent = release.tag;
}

renderHero(detectPlatform(navigator), {});
const [platform, releases] = await Promise.all([clientPlatform(), loadRelease()]);
const activeRelease = platform.os === 'Windows'
  ? releases.windows ?? releases.linux
  : releases.linux ?? releases.windows;
renderRelease(activeRelease, releases.linux);
renderWindows(releases.windows);
renderHero(platform, releases);
