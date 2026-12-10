(() => {
  const samples = window.LIBUVCPP_SAMPLES || [];
  const stage = document.querySelector('#code-stage');
  const frame = document.querySelector('#code-frame');
  const orbit = document.querySelector('#code-node-orbit');
  const tabs = Array.from(document.querySelectorAll('.sample-tab'));
  const fileLabel = document.querySelector('#sample-file');
  const indexLabel = document.querySelector('#sample-index');
  const sourceLabel = document.querySelector('#sample-source-label');
  const copyButton = document.querySelector('#copy-code');
  const sourceButton = document.querySelector('#view-source');
  const toggleButton = document.querySelector('#toggle-cycle');
  const progress = document.querySelector('#cycle-progress');
  const dialog = document.querySelector('#source-dialog');
  const dialogCode = document.querySelector('#source-code');
  const dialogFile = document.querySelector('#source-file-label');
  const dialogLink = document.querySelector('#source-link');
  const closeSource = document.querySelector('#close-source');

  if (!samples.length || !frame || !orbit || !tabs.length) return;

  const reduceMotion = window.matchMedia('(prefers-reduced-motion: reduce)').matches;
  let active = Math.max(0, samples.findIndex((sample) => sample.id === 'http'));
  let auto = !reduceMotion;
  let cycleTimer = null;
  let progressTimer = null;
  let switchTimer = null;

  const escapeHtml = (value) => value
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;')
    .replace(/'/g, '&#39;');

  const TOKEN_RE = /(\/\/[^\n]*|\/\*[\s\S]*?\*\/)|("(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*')|(^\s*#\s*[a-z]+)|\b(void|int|bool|char|size_t|std::string|std::uint\w+|std::int\w+|uvcpp_[A-Za-z0-9_]+|uv_[A-Za-z0-9_]+)\b|\b(if|else|for|while|return|class|struct|namespace|using|const|static|auto|true|false|nullptr)\b|\b(\d+)\b/gm;

  const highlightLine = (line) => {
    let result = '';
    let cursor = 0;
    line.replace(TOKEN_RE, (match, comment, string, preprocessor, type, keyword, number, offset) => {
      result += escapeHtml(line.slice(cursor, offset));
      let cls = '';
      if (comment) cls = 'tok-comment';
      else if (string) cls = 'str';
      else if (preprocessor) cls = 'kw';
      else if (type) cls = 'type';
      else if (keyword) cls = 'kw';
      else if (number) cls = 'num';
      result += `<span class="${cls}">${escapeHtml(match)}</span>`;
      cursor = offset + match.length;
      return match;
    });
    result += escapeHtml(line.slice(cursor));
    return result;
  };

  const highlightCode = (code) => code.split('\n').map((line, i) =>
    `<span class="code-line"><span class="ln">${i + 1}</span>${highlightLine(line) || ' '}</span>`
  ).join('');

  const frameMarkup = (sample) => `
    <div class="terminal-card" data-label="${escapeHtml(sample.label)}">
      <div class="terminal-top">
        <div class="window-dots" aria-hidden="true"><i></i><i></i><i></i></div>
        <span class="terminal-title">${escapeHtml(sample.file)}</span>
        <span class="terminal-lang">C++11</span>
      </div>
      <pre class="code"><code>${highlightCode(sample.code)}</code></pre>
    </div>`;

  orbit.innerHTML = samples.map((sample, i) => `
    <button class="code-node${i === active ? ' is-active' : ''}" type="button" data-sample="${sample.id}" aria-label="查看 ${escapeHtml(sample.label)} 示例" aria-pressed="${i === active}">${escapeHtml(sample.label)}</button>
  `).join('');

  const nodes = Array.from(orbit.querySelectorAll('.code-node'));

  const setPressed = (pressed) => {
    toggleButton?.setAttribute('aria-pressed', String(pressed));
    toggleButton?.setAttribute('aria-label', pressed ? '暂停自动滚动' : '继续自动滚动');
    const icon = toggleButton?.querySelector('#cycle-icon');
    icon?.setAttribute('href', pressed ? '#i-pause' : '#i-play');
  };

  const setProgress = (value) => {
    if (progress) progress.style.width = `${Math.round(Math.max(0, Math.min(1, value)) * 100)}%`;
  };

  const stopAuto = () => {
    auto = false;
    if (cycleTimer) window.clearInterval(cycleTimer);
    if (progressTimer) window.clearInterval(progressTimer);
    cycleTimer = progressTimer = null;
    setPressed(false);
  };

  const startAuto = () => {
    if (reduceMotion) return;
    auto = true;
    setPressed(true);
    if (cycleTimer) window.clearInterval(cycleTimer);
    if (progressTimer) window.clearInterval(progressTimer);
    setProgress(0);
    const cycleMs = 7500;
    let started = performance.now();
    progressTimer = window.setInterval(() => {
      setProgress((performance.now() - started) / cycleMs);
    }, 80);
    cycleTimer = window.setInterval(() => {
      started = performance.now();
      setProgress(0);
      select((active + 1) % samples.length, false);
    }, cycleMs);
  };

  const layoutNodes = () => {
    if (!stage) return;
    const firstLayout = !orbit.dataset.positioned;
    if (firstLayout) orbit.classList.add('is-instant');
    const rect = stage.getBoundingClientRect();
    const rx = Math.min(rect.width * 0.52, 290);
    const ry = Math.min(rect.height * 0.46, 285);
    const frameRect = (frame.querySelector('.terminal-card') || frame).getBoundingClientRect();
    const stepAngle = (360 / samples.length) * Math.PI / 180;
    nodes.forEach((node, i) => {
      const angle = (i - active) * stepAngle - Math.PI / 2;
      let x = Math.cos(angle) * rx;
      let y = Math.sin(angle) * ry;
      // The orbit is decorative, never an overlay: if a node would cover the
      // editor, push it to the nearest safe edge of the card.
      const safeX = frameRect.width / 2 + node.offsetWidth / 2 + 12;
      const safeY = frameRect.height / 2 + node.offsetHeight / 2 + 12;
      if (Math.abs(x) < safeX && Math.abs(y) < safeY) {
        if (safeX - Math.abs(x) < safeY - Math.abs(y)) x = (x < 0 ? -1 : 1) * safeX;
        else y = (y < 0 ? -1 : 1) * safeY;
      }
      const depth = 0.86 + 0.14 * (1 - (y / ry + 1) / 2);
      node.style.transform = `translate(-50%, -50%) translate(${x.toFixed(1)}px, ${y.toFixed(1)}px) scale(${depth.toFixed(2)})`;
    });
    if (firstLayout) {
      orbit.dataset.positioned = 'true';
      window.requestAnimationFrame(() => window.requestAnimationFrame(() => orbit.classList.remove('is-instant')));
    }
  };

  const select = (index, manual = true, animate = true) => {
    active = (index + samples.length) % samples.length;
    const sample = samples[active];
    frame.innerHTML = frameMarkup(sample);
    if (switchTimer) window.clearTimeout(switchTimer);
    frame.classList.remove('is-switching');
    if (animate && !reduceMotion) {
      void frame.offsetWidth;
      frame.classList.add('is-switching');
      switchTimer = window.setTimeout(() => frame.classList.remove('is-switching'), 900);
    }
    nodes.forEach((node, i) => {
      const isActive = i === active;
      node.classList.toggle('is-active', isActive);
      node.setAttribute('aria-pressed', String(isActive));
    });
    tabs.forEach((tab) => {
      const isActive = tab.dataset.sample === sample.id;
      tab.classList.toggle('is-active', isActive);
      tab.setAttribute('aria-selected', String(isActive));
      if (isActive) {
        const strip = tab.parentElement;
        const target = tab.offsetLeft - (strip.clientWidth - tab.clientWidth) / 2;
        strip.scrollTo({ left: Math.max(0, target), behavior: reduceMotion ? 'auto' : 'smooth' });
      }
    });
    if (fileLabel) fileLabel.textContent = sample.file;
    if (indexLabel) indexLabel.textContent = `${String(active + 1).padStart(2, '0')} / ${String(samples.length).padStart(2, '0')}`;
    if (sourceLabel) sourceLabel.textContent = `docs / ${sample.guide}`;
    layoutNodes();
    window.requestAnimationFrame(layoutNodes);
    if (manual) {
      stopAuto();
      setProgress(0);
    }
  };

  const copyActive = async () => {
    const text = samples[active].code;
    const setLabel = (value) => {
      const span = copyButton?.querySelector('span');
      if (span) span.textContent = value;
    };
    try {
      await navigator.clipboard.writeText(text);
    } catch {
      const area = document.createElement('textarea');
      area.value = text;
      area.style.position = 'fixed';
      area.style.opacity = '0';
      document.body.appendChild(area);
      area.select();
      document.execCommand('copy');
      area.remove();
    }
    setLabel('已复制');
    window.setTimeout(() => setLabel('复制'), 1400);
  };

  const openSource = () => {
    const sample = samples[active];
    if (!dialog) {
      window.open(sample.source, '_blank', 'noopener');
      return;
    }
    if (dialogCode) dialogCode.innerHTML = highlightCode(sample.code);
    if (dialogFile) dialogFile.textContent = sample.file;
    if (dialogLink) dialogLink.href = sample.source;
    dialog.showModal();
  };

  nodes.forEach((node) => {
    node.addEventListener('click', () => {
      const index = samples.findIndex((sample) => sample.id === node.dataset.sample);
      if (index >= 0) select(index, true);
    });
  });

  tabs.forEach((tab) => {
    tab.addEventListener('click', () => {
      const index = samples.findIndex((sample) => sample.id === tab.dataset.sample);
      if (index >= 0) select(index, true);
    });
    tab.addEventListener('keydown', (event) => {
      if (event.key !== 'ArrowLeft' && event.key !== 'ArrowRight') return;
      event.preventDefault();
      const index = samples.findIndex((sample) => sample.id === tab.dataset.sample);
      const next = (index + (event.key === 'ArrowRight' ? 1 : -1) + samples.length) % samples.length;
      tabs[next]?.focus();
      select(next, true);
    });
  });

  copyButton?.addEventListener('click', copyActive);
  sourceButton?.addEventListener('click', openSource);
  toggleButton?.addEventListener('click', () => {
    if (auto) stopAuto();
    else startAuto();
  });
  closeSource?.addEventListener('click', () => dialog?.close());
  dialog?.addEventListener('click', (event) => {
    if (event.target === dialog) dialog.close();
  });

  if (typeof ResizeObserver !== 'undefined' && stage) {
    new ResizeObserver(layoutNodes).observe(stage);
  } else {
    window.addEventListener('resize', layoutNodes, { passive: true });
  }

  select(active, false, false);
  window.requestAnimationFrame(layoutNodes);
  window.addEventListener('load', layoutNodes, { once: true });
  if (auto) startAuto();
  else {
    setPressed(false);
    setProgress(0);
  }
})();
