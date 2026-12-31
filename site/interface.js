function setupTransfer() {
  let lanes = [...document.querySelectorAll('.lane div')];
  const bytes = document.querySelector('#transfer-bytes');
  const percent = document.querySelector('#transfer-percent');
  const rate = document.querySelector('#transfer-rate');
  const eta = document.querySelector('#transfer-eta');
  const state = document.querySelector('#transfer-state');
  const controls = document.querySelector('.transfer-controls');
  const slider = document.querySelector('#speed-limit');
  const limit = document.querySelector('#limit-value');
  const toggle = document.querySelector('#transfer-toggle');
  const motion = matchMedia('(prefers-reduced-motion: reduce)');
  const total = 2048;
  const initial = [40, 22, 57, 31, 18, 38, 29, 21].map((value) => value / 100);
  const seedWeights = [1.05, .85, 1.24, .93, 1.14, .86, 1.02, .91];
  let weights = [...seedWeights];
  let progress = [...initial];
  let running = !motion.matches;
  let elapsed = 0;
  let lastTick = performance.now();

  function update(seconds = 0) {
    const activeWeight = weights.reduce((sum, weight, index) => sum + (progress[index] < 1 ? weight : 0), 0);
    const capacity = 51 + 4 * Math.sin(elapsed / 2);
    const requestedRate = running ? Math.min(Number(slider.value), capacity * activeWeight / 8) : 0;
    let received = 0;
    let transferred = 0;

    for (const [index, lane] of lanes.entries()) {
      const previous = progress[index];
      if (previous < 1 && seconds > 0) {
        progress[index] = Math.min(1, previous + requestedRate * weights[index] / activeWeight * seconds / (total / lanes.length));
      }
      received += progress[index] * total / lanes.length;
      transferred += (progress[index] - previous) * total / lanes.length;
      lane.style.setProperty('--fill', `${progress[index] * 100}%`);
    }

    const complete = progress.every((value) => value === 1);
    if (complete) running = false;
    const displayedRate = running ? (seconds ? transferred / seconds : requestedRate) : 0;
    bytes.textContent = `${Math.floor(received).toLocaleString('en-US')} MB`;
    percent.textContent = `${Math.floor(received / total * 100)}%`;
    rate.textContent = `${displayedRate.toFixed(1)} MB/s`;
    eta.textContent = displayedRate ? `~${Math.ceil((total - received) / displayedRate)} s` : '—';
    state.textContent = complete ? 'Simulation complete' : running ? 'Simulation running' : 'Simulation paused';
    toggle.textContent = complete ? 'Replay' : running ? 'Pause' : 'Resume';
  }

  function reset() {
    progress.fill(0);
    elapsed = 0;
    lastTick = performance.now();
    update();
  }
  document.querySelector('#reset').addEventListener('click', reset);
  const segments = document.querySelector('.segments');
  const template = segments.firstElementChild.cloneNode(true);
  for (const button of controls.querySelectorAll('[data-count]')) {
    button.addEventListener('click', () => {
      const count = Number(button.dataset.count);
      const average = progress.reduce((sum, value) => sum + value, 0) / progress.length;
      const rows = Array.from({ length: count }, (_, index) => {
        const row = template.cloneNode(true);
        row.firstElementChild.textContent = String(index + 1).padStart(2, '0');
        return row;
      });
      segments.replaceChildren(...rows);
      lanes = rows.map(row => row.lastElementChild);
      weights = rows.map((_, index) => seedWeights[index % seedWeights.length]);
      progress = rows.map(() => average);
      document.querySelector('#connection-count').textContent = count + (count === 1 ? ' connection' : ' connections');
      for (const option of controls.querySelectorAll('[data-count]')) option.setAttribute('aria-pressed', String(option === button));
      update();
    });
  }
  slider.addEventListener('input', () => {
    limit.value = `${slider.value} MB/s`;
    slider.setAttribute('aria-valuetext', `${slider.value} megabytes per second`);
    update();
  });
  toggle.addEventListener('click', () => {
    if (progress.every((value) => value === 1)) {
      progress.fill(0);
      elapsed = 0;
    }
    running = !running;
    lastTick = performance.now();
    update();
  });
  motion.addEventListener('change', () => {
    if (motion.matches) {
      running = false;
      update();
    }
  });
  window.setInterval(() => {
    const now = performance.now();
    const seconds = Math.min((now - lastTick) / 1000, .3);
    lastTick = now;
    if (running && !document.hidden) {
      elapsed += seconds;
      update(seconds);
    }
  }, 250);

  controls.hidden = false;
  update();
}

function setupCommands() {
  const controls = document.querySelector('.command-switch');
  const choices = [...controls.querySelectorAll('button')];
  const panels = choices.map((button) => document.getElementById(button.getAttribute('aria-controls')));
  const copy = document.querySelector('#copy-command');
  const status = document.querySelector('#copy-status');
  let active;

  function select(panel) {
    active = panel;
    for (const [index, choice] of choices.entries()) {
      const selected = panels[index] === panel;
      choice.setAttribute('aria-pressed', selected);
      panels[index].hidden = !selected;
    }
    copy.textContent = 'Copy';
    status.textContent = '';
  }

  function selectFromHash() {
    const target = panels.find((panel) => `#${panel.id}` === location.hash);
    if (target) select(target);
    return target;
  }

  choices.forEach((button, index) => {
    button.addEventListener('click', () => select(panels[index]));
  });
  window.addEventListener('hashchange', () => {
    selectFromHash()?.scrollIntoView();
  });
  for (const panel of panels) {
    for (const link of document.querySelectorAll(`a[href="#${panel.id}"]`)) {
      link.addEventListener('click', () => select(panel));
    }
  }

  copy.addEventListener('click', async () => {
    const panel = active;
    try {
      await navigator.clipboard.writeText(panel.querySelector('code').textContent);
      if (active !== panel) return;
      copy.textContent = 'Copied';
      status.textContent = 'Commands copied.';
    } catch {
      if (active !== panel) return;
      copy.textContent = 'Retry copy';
      status.textContent = 'Clipboard unavailable. Select the commands to copy them.';
    }
  });

  if (!selectFromHash()) select(panels[0]);
  controls.hidden = false;
  copy.hidden = !navigator.clipboard;
}

setupTransfer();
setupCommands();

const theme = document.querySelector('#theme');
const systemTheme = matchMedia('(prefers-color-scheme: dark)');
function showTheme() {
  const dark = (document.documentElement.dataset.theme || (systemTheme.matches ? 'dark' : 'light')) === 'dark';
  theme.setAttribute('aria-pressed', String(dark));
  theme.textContent = dark ? '☾ Dark' : '☀ Light';
}
theme.onclick = () => {
  const next = theme.getAttribute('aria-pressed') === 'true' ? 'light' : 'dark';
  document.documentElement.dataset.theme = next;
  try { localStorage.setItem('cdm-theme', next); } catch {}
  showTheme();
};
systemTheme.addEventListener('change', showTheme);
showTheme();
theme.hidden = false;
const hashCopy = document.querySelector('#copy-hash');
hashCopy.hidden = !navigator.clipboard;
hashCopy.onclick = async () => {
  try {
    await navigator.clipboard.writeText(document.querySelector('#hash-command').textContent);
    hashCopy.textContent = 'Copied';
  } catch {
    hashCopy.textContent = 'Select command to copy';
  }
};
