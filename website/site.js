(() => {
  const reduceMotion = window.matchMedia('(prefers-reduced-motion: reduce)').matches;
  const header = document.querySelector('.site-header');
  const menuButton = document.querySelector('#menu-toggle');
  const nav = document.querySelector('#site-nav');

  const setHeader = () => {
    if (!header) return;
    header.classList.toggle('is-scrolled', window.scrollY > 12);
  };
  setHeader();
  window.addEventListener('scroll', setHeader, { passive: true });

  if (menuButton && nav) {
    menuButton.addEventListener('click', () => {
      const open = nav.classList.toggle('is-open');
      menuButton.setAttribute('aria-expanded', String(open));
      menuButton.setAttribute('aria-label', open ? '关闭导航' : '打开导航');
    });
    nav.addEventListener('click', (event) => {
      if (event.target.closest('a')) {
        nav.classList.remove('is-open');
        menuButton.setAttribute('aria-expanded', 'false');
      }
    });
  }

  const revealItems = document.querySelectorAll('.reveal');
  if ('IntersectionObserver' in window && !reduceMotion) {
    const observer = new IntersectionObserver((entries) => {
      entries.forEach((entry) => {
        if (entry.isIntersecting) {
          entry.target.classList.add('is-visible');
          observer.unobserve(entry.target);
        }
      });
    }, { threshold: 0.12, rootMargin: '0px 0px -40px' });
    revealItems.forEach((item) => observer.observe(item));
  } else {
    revealItems.forEach((item) => item.classList.add('is-visible'));
  }

  const animateNumber = (element) => {
    if (element.dataset.animated === 'true') return;
    element.dataset.animated = 'true';
    const target = Number(element.dataset.count || 0);
    const suffix = element.dataset.suffix || '';
    const decimals = String(element.dataset.count || '').includes('.') ? 1 : 0;
    const duration = reduceMotion ? 0 : 1100;
    const start = performance.now();
    const step = (now) => {
      const progress = duration === 0 ? 1 : Math.min((now - start) / duration, 1);
      const eased = 1 - Math.pow(1 - progress, 3);
      element.textContent = `${(target * eased).toFixed(decimals)}${suffix}`;
      if (progress < 1) requestAnimationFrame(step);
    };
    requestAnimationFrame(step);
  };

  const counters = document.querySelectorAll('[data-count]');
  if ('IntersectionObserver' in window) {
    const counterObserver = new IntersectionObserver((entries) => {
      entries.forEach((entry) => {
        if (entry.isIntersecting) {
          animateNumber(entry.target);
          counterObserver.unobserve(entry.target);
        }
      });
    }, { threshold: 0.5 });
    counters.forEach((counter) => counterObserver.observe(counter));
  } else {
    counters.forEach(animateNumber);
  }

  // GitHub is the source of truth for the community numbers. A rate limit or
  // offline visit should leave the em dash, never a fabricated count.
  const stars = document.querySelectorAll('[data-star-count]');
  if (stars.length) {
    fetch('https://api.github.com/repos/Antruly/libuvcpp', {
      headers: { Accept: 'application/vnd.github+json' },
    })
      .then((response) => {
        if (!response.ok) throw new Error(`GitHub API ${response.status}`);
        return response.json();
      })
      .then((repo) => {
        if (typeof repo.stargazers_count !== 'number') return;
        const value = repo.stargazers_count >= 1000
          ? `${(repo.stargazers_count / 1000).toFixed(1)}k`
          : String(repo.stargazers_count);
        stars.forEach((star) => { star.textContent = value; });
      })
      .catch(() => { /* keep the placeholder */ });
  }

  if (!reduceMotion && window.matchMedia('(pointer: fine)').matches) {
    const visual = document.querySelector('.hero-visual');
    if (visual) {
      visual.addEventListener('pointermove', (event) => {
        const rect = visual.getBoundingClientRect();
        const x = (event.clientX - rect.left) / rect.width - 0.5;
        const y = (event.clientY - rect.top) / rect.height - 0.5;
        visual.style.transform = `translate3d(${x * 6}px, ${y * 6}px, 0)`;
      });
      visual.addEventListener('pointerleave', () => { visual.style.transform = ''; });
    }
  }
})();
