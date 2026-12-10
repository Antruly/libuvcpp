(() => {
  const samples = window.LIBUVCPP_SAMPLES || [];
  const stage = document.querySelector('#code-stage');
  const ring = document.querySelector('#code-ring');
  const tabs = Array.from(document.querySelectorAll('.sample-tab'));
  const fileLabel = document.querySelector('#sample-file');
  const indexLabel = document.querySelector('#sample-index');
  const sourceLabel = document.querySelector('#sample-source-label');
  const copyButton = document.querySelector('#copy-code');
  const sourceButton = document.querySelector('#view-source');
  const toggleButton = document.querySelector('#toggle-cycle');
  const dialog = document.querySelector('#source-dialog');
  const dialogCode = document.querySelector('#source-code');
  const dialogFile = document.querySelector('#source-file-label');
  const dialogLink = document.querySelector('#source-link');
  const closeSource = document.querySelector('#close-source');
  const copySourceButton = document.querySelector('#copy-source');
  const prevButton = document.querySelector('#prev-page');
  const nextButton = document.querySelector('#next-page');

  if (!samples.length || !stage || !ring || !tabs.length) return;

  const reduceMotion = window.matchMedia('(prefers-reduced-motion: reduce)').matches;
  const step = 360 / samples.length;
  let active = Math.max(0, samples.findIndex((sample) => sample.id === 'http'));
  let auto = !reduceMotion;
  let cycleTimer = null;
  let progressTimer = null;
  let hovered = false;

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

  const slideMarkup = (sample, i) => `
    <article class="code-slide${i === active ? ' is-active' : ''}" data-sample="${sample.id}" data-label="${escapeHtml(sample.label)}" title="双击放大 ${escapeHtml(sample.file)}" style="--i:${i}; --step:${step}deg" aria-hidden="${i !== active}">
      <div class="terminal-card" data-label="${escapeHtml(sample.label)}">
        <div class="terminal-top">
          <div class="window-dots" aria-hidden="true"><i></i><i></i><i></i></div>
          <span class="terminal-title">${escapeHtml(sample.file)}</span>
          <span class="terminal-lang">C++11</span>
        </div>
        <pre class="code"><code>${highlightCode(sample.code)}</code></pre>
      </div>
    </article>`;

  ring.innerHTML = samples.map(slideMarkup).join('');
  ring.style.setProperty('--step', `${step}deg`);
  ring.style.setProperty('--ring-rot', `${-active * step}deg`);

  const slides = Array.from(ring.querySelectorAll('.code-slide'));

  const setPressed = (pressed) => {
    toggleButton?.setAttribute('aria-pressed', String(pressed));
    toggleButton?.setAttribute('aria-label', pressed ? '暂停自动滚动' : '继续自动滚动');
    const icon = toggleButton?.querySelector('#cycle-icon');
    icon?.setAttribute('href', pressed ? '#i-pause' : '#i-play');
  };

  const setProgress = () => {};

  const clearTimers = () => {
    if (cycleTimer) window.clearInterval(cycleTimer);
    if (progressTimer) window.clearInterval(progressTimer);
    cycleTimer = progressTimer = null;
  };

  const stopAuto = () => {
    auto = false;
    clearTimers();
    setPressed(false);
  };

  const startAuto = () => {
    if (reduceMotion) return;
    auto = true;
    setPressed(true);
    clearTimers();
    setProgress(0);
    const cycleMs = 5000;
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

  const select = (index, manual = true) => {
    active = (index + samples.length) % samples.length;
    const sample = samples[active];
    ring.style.setProperty('--ring-rot', `${-active * step}deg`);
    slides.forEach((slide, i) => {
      const isActive = i === active;
      const distance = Math.min(Math.abs(i - active), samples.length - Math.abs(i - active));
      slide.classList.toggle('is-active', isActive);
      slide.classList.toggle('is-adjacent', distance === 1);
      slide.setAttribute('aria-hidden', String(!isActive));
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
    if (manual) {
      clearTimers();
      setProgress(0);
      if (auto && !hovered) startAuto();
    }
  };

  const copyActive = () => copyText(samples[active].code, copyButton);

  const copyText = async (text, button) => {
    const setLabel = (value) => {
      const span = button?.querySelector('span');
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

  slides.forEach((slide) => {
    slide.addEventListener('click', () => {
      const index = samples.findIndex((sample) => sample.id === slide.dataset.sample);
      if (index >= 0 && index !== active) select(index, true);
    });
    slide.addEventListener('dblclick', (event) => {
      event.preventDefault();
      const index = samples.findIndex((sample) => sample.id === slide.dataset.sample);
      if (index >= 0 && index !== active) select(index, true);
      openSource();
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

  // Pause while the pointer is inside the code carousel, resume on leave.
  // Manual tab/page selection still stops autoplay permanently.
  stage.addEventListener('pointerenter', () => {
    hovered = true;
    if (auto) clearTimers();
  });
  stage.addEventListener('pointerleave', () => {
    hovered = false;
    if (auto) startAuto();
  });

  const stepPage = (direction) => select((active + direction + samples.length) % samples.length, true);

  prevButton?.addEventListener('click', () => stepPage(-1));
  nextButton?.addEventListener('click', () => stepPage(1));

  let drag = null;
  let suppressClick = false;
  stage.addEventListener('pointerdown', (event) => {
    if (event.button !== 0 || event.target.closest('button, a')) return;
    drag = { x: event.clientX, y: event.clientY, pointerId: event.pointerId, moved: false };
    stage.classList.add('is-dragging');
    stage.setPointerCapture?.(event.pointerId);
  });
  stage.addEventListener('pointermove', (event) => {
    if (!drag || event.pointerId !== drag.pointerId) return;
    const dx = event.clientX - drag.x;
    const dy = event.clientY - drag.y;
    if (Math.abs(dx) > 12 && Math.abs(dx) > Math.abs(dy)) drag.moved = true;
  });
  const endDrag = (event) => {
    if (!drag) return;
    const dx = event.clientX - drag.x;
    const moved = drag.moved;
    drag = null;
    stage.classList.remove('is-dragging');
    if (!moved) return;
    suppressClick = true;
    stepPage(dx < 0 ? 1 : -1);
    window.setTimeout(() => { suppressClick = false; }, 0);
  };
  stage.addEventListener('pointerup', endDrag);
  stage.addEventListener('pointercancel', () => {
    drag = null;
    stage.classList.remove('is-dragging');
  });
  stage.addEventListener('click', (event) => {
    if (!suppressClick) return;
    event.preventDefault();
    event.stopPropagation();
    suppressClick = false;
  }, true);

  let wheelLocked = false;
  stage.addEventListener('wheel', (event) => {
    const delta = Math.abs(event.deltaX) > Math.abs(event.deltaY) ? event.deltaX : event.deltaY;
    if (!delta) return;
    event.preventDefault();
    if (wheelLocked) return;
    wheelLocked = true;
    window.setTimeout(() => { wheelLocked = false; }, 420);
    stepPage(delta > 0 ? 1 : -1);
  }, { passive: false });

  copyButton?.addEventListener('click', copyActive);
  copySourceButton?.addEventListener('click', () => copyText(samples[active].code, copySourceButton));
  sourceButton?.addEventListener('click', openSource);
  toggleButton?.addEventListener('click', () => {
    if (auto) stopAuto();
    else startAuto();
  });
  closeSource?.addEventListener('click', () => dialog?.close());
  dialog?.addEventListener('click', (event) => {
    if (event.target === dialog) dialog.close();
  });

  select(active, false);
  if (auto) startAuto();
  else {
    setPressed(false);
    setProgress(0);
  }
})();
