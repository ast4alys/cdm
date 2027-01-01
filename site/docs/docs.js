const theme = document.querySelector('#theme');
const systemTheme = matchMedia('(prefers-color-scheme: dark)');

function showTheme() {
  const dark = (document.documentElement.dataset.theme || (systemTheme.matches ? 'dark' : 'light')) === 'dark';
  theme.setAttribute('aria-pressed', String(dark));
  theme.textContent = dark ? '☾ Dark' : '☀ Light';
}

theme.addEventListener('click', () => {
  const next = theme.getAttribute('aria-pressed') === 'true' ? 'light' : 'dark';
  document.documentElement.dataset.theme = next;
  try { localStorage.setItem('cdm-theme', next); } catch {}
  showTheme();
});
systemTheme.addEventListener('change', showTheme);
showTheme();
theme.hidden = false;

const menu = document.querySelector('.docs-menu');
const sidebar = document.querySelector('.docs-sidebar');
const nav = document.querySelector('#docs-nav');
const mobile = matchMedia('(max-width: 740px)');
const menuOpen = () => menu.getAttribute('aria-expanded') === 'true';

function closeMenu(restoreFocus = false) {
  menu.setAttribute('aria-expanded', 'false');
  if (restoreFocus && mobile.matches) menu.focus();
}

menu.addEventListener('click', () => menu.setAttribute('aria-expanded', String(!menuOpen())));
mobile.addEventListener('change', () => closeMenu(nav.contains(document.activeElement)));
document.addEventListener('click', (event) => {
  if (menuOpen() && !sidebar.contains(event.target)) closeMenu();
});
document.querySelector('.docs-tools').hidden = false;

for (const pre of document.querySelectorAll('.doc-prose pre')) {
  const code = pre.querySelector('code') || pre;
  pre.tabIndex = 0;
  if (!navigator.clipboard) continue;
  const wrapper = document.createElement('div');
  wrapper.className = 'doc-code';
  const toolbar = document.createElement('div');
  toolbar.className = 'doc-code-tools';
  const label = document.createElement('span');
  const language = [...code.classList].find((name) => name.startsWith('language-'));
  const names = { sh: 'Shell', bash: 'Shell', powershell: 'PowerShell', toml: 'TOML', json: 'JSON' };
  label.textContent = names[language?.slice(9)] || 'Code';
  const button = document.createElement('button');
  button.type = 'button';
  button.className = 'button';
  button.textContent = 'Copy';
  button.setAttribute('aria-label', 'Copy code');
  const status = document.createElement('span');
  status.className = 'sr-only';
  status.setAttribute('role', 'status');
  button.addEventListener('click', async () => {
    try {
      await navigator.clipboard.writeText(code.textContent.replace(/\n$/, ''));
      button.textContent = 'Copied';
      status.textContent = 'Code copied.';
    } catch {
      button.textContent = 'Retry copy';
      status.textContent = 'Clipboard unavailable. Select the code to copy it.';
    }
  });
  toolbar.append(label, button, status);
  pre.replaceWith(wrapper);
  wrapper.append(toolbar, pre);
}

const dialog = document.querySelector('.search-dialog');
const query = document.querySelector('#search-query');
const status = document.querySelector('.search-status');
const results = document.querySelector('.search-results');
let indexRequest;
let searchTrigger;

function loadIndex() {
  if (!indexRequest) {
    indexRequest = fetch('search-index.json').then((response) => {
      if (!response.ok) throw new Error('Search index unavailable');
      return response.json();
    }).catch((error) => {
      indexRequest = undefined;
      throw error;
    });
  }
  return indexRequest;
}

async function search() {
  const value = query.value.trim().toLowerCase();
  results.replaceChildren();
  if (!value) {
    status.textContent = 'Enter a page title or heading.';
    return;
  }
  status.textContent = 'Searching…';
  try {
    const index = await loadIndex();
    if (value !== query.value.trim().toLowerCase()) return;
    const words = value.split(/\s+/);
    const matches = index.filter(({ title, detail }) => {
      const searchable = `${title} ${detail}`.toLowerCase();
      return words.every((word) => searchable.includes(word));
    }).sort((a, b) => Number(b.title.toLowerCase().includes(value)) - Number(a.title.toLowerCase().includes(value)));
    const shown = matches.slice(0, 16);
    status.textContent = matches.length > shown.length ? `Showing ${shown.length} of ${matches.length} results.`
      : matches.length ? `${matches.length} ${matches.length === 1 ? 'result' : 'results'}.` : 'No matching pages or headings.';
    for (const { url, title, detail } of shown) {
      const item = document.createElement('li');
      const link = document.createElement('a');
      const context = document.createElement('small');
      link.href = url;
      link.textContent = title;
      context.textContent = detail;
      link.append(context);
      item.append(link);
      results.append(item);
    }
  } catch {
    if (value === query.value.trim().toLowerCase()) status.textContent = 'Search unavailable. Use the docs menu to find a page.';
  }
}

function openSearch() {
  if (dialog.open) return;
  searchTrigger = document.activeElement;
  closeMenu();
  dialog.showModal();
  query.focus();
  query.select();
  search();
}

document.querySelector('.docs-search').addEventListener('click', openSearch);
query.addEventListener('input', search);
query.addEventListener('keydown', (event) => {
  if (['ArrowDown', 'Enter'].includes(event.key) && results.firstElementChild) {
    event.preventDefault();
    const first = results.querySelector('a');
    if (event.key === 'Enter') first.click();
    else first.focus();
  }
});
results.addEventListener('keydown', (event) => {
  if (!['ArrowDown', 'ArrowUp'].includes(event.key)) return;
  const item = event.target.closest('li');
  if (!item) return;
  event.preventDefault();
  const next = event.key === 'ArrowDown' ? item.nextElementSibling : item.previousElementSibling;
  if (next) next.querySelector('a').focus();
  else if (event.key === 'ArrowUp') query.focus();
});
results.addEventListener('click', (event) => {
  const link = event.target.closest('a');
  if (link && !event.ctrlKey && !event.metaKey && !event.shiftKey && !event.altKey) dialog.close();
});
dialog.addEventListener('close', () => {
  if (searchTrigger?.getClientRects().length) searchTrigger.focus({ preventScroll: true });
  else document.querySelector('.docs-search').focus({ preventScroll: true });
});
document.addEventListener('keydown', (event) => {
  if (event.key === 'Escape' && dialog.open) {
    event.preventDefault();
    dialog.close();
    return;
  }
  if (event.key === 'Escape' && menuOpen()) closeMenu(true);
  const editable = event.target.closest('input, textarea, select, [contenteditable]');
  if ((event.key === '/' && !editable && !event.altKey && !event.ctrlKey && !event.metaKey) ||
      (event.key.toLowerCase() === 'k' && (event.metaKey || event.ctrlKey))) {
    event.preventDefault();
    openSearch();
  }
});
