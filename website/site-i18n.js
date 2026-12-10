/* Automatic browser-language default, with a manual override. */
(() => {
  const TEXT = {
    '跳到主要内容': 'Skip to content',
    '为什么': 'Why',
    '模块': 'Modules',
    '跑分': 'Benchmarks',
    '场景': 'Use cases',
    '项目': 'Projects',
    '文档': 'Docs',
    '安装': 'Install',
    '开始构建': 'Start building',
    '查看源码': 'View source',
    '个预编译平台': 'prebuilt platforms',
    '个核心依赖': 'core dependency',
    '篇开发者指南': 'developer guides',
    '复制': 'Copy',
    'libuv 的能力，C++ 的表达。': 'The power of libuv, expressed in C++.',
    '不做另一套运行时，也不要求你放弃现有 C++ 代码。只把 libuv 的异步能力包成可读、可组合、可测试的类型。': 'No second runtime, and no need to abandon your existing C++ code. We package libuv’s async capabilities into readable, composable, testable types.',
    '异步是默认，同步是选择': 'Async by default, synchronous by choice',
    '同一套 API 提供 callback、future 和同步等待模式。事件循环、句柄生命周期和错误路径都有明确的所有权规则。': 'One API surface with callbacks, futures and blocking waits. Event loops, handle lifetimes and error paths all have explicit ownership rules.',
    '一个栈，从 socket 到服务': 'One stack from socket to service',
    'TCP/UDP、TLS、HTTP/1.1、HTTP/2、HTTP/3、WebSocket、WebApp、数据库和 ORM 共享同一个 loop。': 'TCP/UDP, TLS, HTTP/1.1, HTTP/2, HTTP/3, WebSocket, WebApp, databases and ORM share the same loop.',
    '为每请求成本而设计': 'Designed around per-request cost',
    '零拷贝缓冲、可复用 peer、内存池和可选的优化写路径。基准与回归门禁一起放进仓库，而不是发布前才想起。': 'Zero-copy buffers, reusable peers, pooled memory and optional fast write paths. Benchmarks and regression gates live in the repo, not in release-week memory.',
    '为生产而约束': 'Constrained for production',
    '请求上限、慢客户端超时、监听队列、解析器边界和 C ABI 符号锁。默认值保守，需要时再打开。': 'Request caps, slow-client timeouts, listen queues, parser bounds and a locked C ABI. Conservative defaults, explicit opt-ins.',
    '按需打开，而不是一开始全押上。': 'Opt in as needed, not all at once.',
    '从小核心开始。每个模块一个 CMake 开关，关闭时连源文件都不参与编译。': 'Start with a small core. Every module is a CMake switch; when it is off, its sources do not compile.',
    '事件循环、timer、async、stream、process、signal。其他一切模块的地基。': 'Event loop, timers, async work, streams, processes and signals. The foundation for every other module.',
    '服务器、客户端、socket handoff、SOCKS5 与低层读写。': 'Servers, clients, socket handoff, SOCKS5 and low-level reads and writes.',
    'HTTP/1.1 客户端与服务端、WS、静态文件、压缩、路由。': 'HTTP/1.1 client and server, WebSocket, static files, compression and routing.',
    '路由、中间件、上传、会话、SSE、WS 房间和可观测性。': 'Routing, middleware, uploads, sessions, SSE, WebSocket rooms and observability.',
    '多路复用、流控、ALPN、QUIC 与 WebTransport。': 'Multiplexing, flow control, ALPN, QUIC and WebTransport.',
    'SQLite / MySQL / PostgreSQL / ODBC、连接池、ORM、MongoDB、Redis、JSON。': 'SQLite / MySQL / PostgreSQL / ODBC, connection pools, ORM, MongoDB, Redis and JSON.',
    '查看全部 35 篇开发者指南': 'Browse all 35 developer guides',
    '快，不是形容词。': 'Fast is not an adjective.',
    'libuvcpp 的公开跑分来自': 'libuvcpp’s public numbers come from',
    '：同一套机器、同一套生成器、可复核的原始结果。下面是一轮公开榜单的代表性读数；最新结果见平台。': ': the same machine, the same generator, reproducible raw results. The figures below are a representative published round; see the platform for the latest.',
    '打开 HttpArena 实时榜单': 'Open the live HttpArena leaderboard',
    '适合那些“延迟就是功能”的地方。': 'Built for places where latency is the feature.',
    '如果你已经在写 C++，又不想为了一个 HTTP 服务引入第二套运行时，libuvcpp 把事件循环和业务代码放在同一层。': 'If you already write C++, and do not want a second runtime just to serve HTTP, libuvcpp keeps the event loop and your business code in the same layer.',
    'API 与微服务': 'APIs and microservices',
    'HTTP/1.1 + JSON + 连接池，适合低延迟内部服务、边缘服务和网关后端。': 'HTTP/1.1 + JSON + connection pools for low-latency internal services, edge services and gateway backends.',
    '实时连接': 'Realtime connections',
    'WebSocket、SSE 与事件驱动模型，适合协作、推送、监控和游戏后端。': 'WebSocket, SSE and an event-driven model for collaboration, push, monitoring and game backends.',
    '现代协议边缘': 'The modern protocol edge',
    'HTTP/2、HTTP/3、QUIC 和 TLS 在同一个连接生命周期内管理，不再拼接多套栈。': 'HTTP/2, HTTP/3, QUIC and TLS managed in one connection lifecycle, without stitching together multiple stacks.',
    '嵌入式与桌面': 'Embedded and desktop',
    '核心依赖只有 libuv；按需裁剪模块，适合设备控制、桌面工具和本地服务。': 'The only core dependency is libuv. Trim modules as needed for device control, desktop tools and local services.',
    '从 libuvcpp 生长出来的项目。': 'Projects growing out of libuvcpp.',
    '真实的 NVR、ONVIF、调试、远程桌面和恢复工具。uvp 是把它们连接起来的 AI 原生工作流。': 'Real NVR, ONVIF, debugging, remote desktop and recovery tools. uvp is the AI-native workflow that connects them.',
    '描述一个 C++ Web 服务，得到能构建、能运行、能回答的普通 libuvcpp 代码——并且有证据，而不是猜测。': 'Describe a C++ web service. Get ordinary libuvcpp code that builds, runs and answers — backed by evidence, not assumptions.',
    '一个 CLI 和一个 MCP 共享 23 个工具契约。生成的项目就是 CMake + libuvcpp；离开 uvp，代码仍然是你的。': 'One CLI and one MCP server share 23 tool contracts. The generated project is plain CMake + libuvcpp; leave uvp behind and keep the code.',
    '开源的软件 NVR：ONVIF/RTSP 接入、录像、回放、RTSP 转发；C++/libuvcpp 服务端与 Vue 3 控制台。': 'Open-source software NVR: ONVIF/RTSP ingest, recording, playback and RTSP forwarding; a C++/libuvcpp server with a Vue 3 console.',
    '把 Windows 桌面变成标准 ONVIF Profile S 网络摄像机：多通道、主/子双码流、音频、OSD，以及 Vue 控制台。': 'Turn a Windows desktop into a standard ONVIF Profile S camera: multi-channel, main/sub streams, audio, OSD and a Vue console.',
    '基于 libuvcpp 的多协议 Web 调试工作台和网关，覆盖 HTTP、WebSocket、HTTP/2/3、SOCKS5、TLS 等协议。': 'A libuvcpp-powered multi-protocol web debugging workbench and gateway for HTTP, WebSocket, HTTP/2/3, SOCKS5 and TLS.',
    'Web-first 跨平台远程桌面：C++/libuvcpp 核心，加上原生 WebView shell，让控制端和被控端都能轻量运行。': 'Web-first cross-platform remote desktop: a C++/libuvcpp core with native WebView shells, lightweight on both controller and host.',
    'moLink 的设备目录与管理服务：SQLite/PostgreSQL、管理控制台、域组码，以及三平台安装包。': 'The device directory and management service for moLink: SQLite/PostgreSQL, an admin console, domain group codes and installers for three platforms.',
    '不依赖第三方恢复引擎的 Windows 数据恢复工具：直接解析 NTFS / FAT / exFAT 结构，重建目录树并恢复文件。': 'A Windows data recovery tool with no third-party recovery engine: parse NTFS / FAT / exFAT directly, rebuild the directory tree and recover files.',
    '小内核，宽边界。': 'A small core with wide boundaries.',
    '核心只要求 C++11、CMake 3.20+ 和 libuv。TLS、压缩、HTTP/2、HTTP/3、数据库和 JSON 后端都是可选模块；不打开就不编译。': 'The core needs only C++11, CMake 3.20+ and libuv. TLS, compression, HTTP/2, HTTP/3, databases and JSON backends are optional; if you do not enable them, they are not compiled.',
    '查看完整依赖矩阵': 'See the full dependency matrix',
    '如果它省下了你一个周末，': 'If it saved you a weekend,',
    '给它一颗 star。': 'give it a star.',
    'libuvcpp 在 GitHub 上公开开发。报告问题、提交 PR、分享你的项目，或者只是来看看事件循环还能怎么写。': 'libuvcpp is developed in the open on GitHub. Report a bug, send a PR, share your project, or just come and see another way to write an event loop.',
    '报告问题 / 提建议': 'Report an issue / suggest a feature',
    '参与贡献': 'Contribute',
    '关注作者': 'Follow the author',
    '从 35 篇指南和编译过的代码片段开始': 'Start with 35 guides and compiled code samples',
    '找 good first issue，或从文档和示例开始': 'Find a good first issue, or start with the docs and examples',
    '取一个预编译包，或从源码构建': 'Grab a prebuilt package, or build from source',
    '完整源码': 'Full source',
    '在 GitHub 查看指南': 'View the guide on GitHub',
    '开发者文档': 'Developer docs'
  };

  const HTML = {
    'hero.title': {
      zh: '把网络服务<br><span class="gradient-text">写得像 C++<br>一样漂亮。</span>',
      en: 'Write network services<br><span class="gradient-text">as beautifully as C++.</span>'
    },
    'hero.lead': {
      zh: 'libuvcpp 是 libuv 的现代 C++11 封装：一个事件循环，从 TCP/UDP 一路覆盖到 HTTP/3、WebSocket、TLS、数据库和 Web 应用框架。高性能，但不牺牲可读性。',
      en: 'libuvcpp is a modern C++11 wrapper for libuv: one event loop from TCP/UDP through HTTP/3, WebSocket, TLS, databases and web app frameworks. Fast, without giving up readability.'
    }
  };

  const meta = {
    title: 'libuvcpp — Modern C++11 networking on libuv',
    description: {
      zh: 'libuvcpp 是基于 libuv 的现代 C++11 封装库：事件循环、TCP/UDP、HTTP/1.1、HTTP/2、HTTP/3、QUIC、WebSocket、数据库与单表 ORM。',
      en: 'libuvcpp is a modern C++11 wrapper for libuv: event loop, TCP/UDP, HTTP/1.1, HTTP/2, HTTP/3, QUIC, WebSocket, databases and a single-table ORM.'
    }
  };

  const normalize = (value) => (value || '').trim();

  const applyText = (root, lang) => {
    const walker = document.createTreeWalker(root, NodeFilter.SHOW_TEXT);
    const nodes = [];
    while (walker.nextNode()) nodes.push(walker.currentNode);
    nodes.forEach((node) => {
      const parent = node.parentElement;
      if (!parent || parent.closest('pre, code, script, style, [data-i18n-html]')) return;
      if (typeof node.__uvcppOriginal !== 'string') node.__uvcppOriginal = node.nodeValue;
      const original = node.__uvcppOriginal;
      const key = normalize(original);
      if (!key || !TEXT[key]) return;
      const leading = original.match(/^\s*/)[0];
      const trailing = original.match(/\s*$/)[0];
      node.nodeValue = `${leading}${lang === 'en' ? TEXT[key] : key}${trailing}`;
    });
  };

  const applyHtml = (lang) => {
    document.querySelectorAll('[data-i18n-html]').forEach((element) => {
      const entry = HTML[element.dataset.i18nHtml];
      if (!entry) return;
      if (!element.dataset.zhHtml) element.dataset.zhHtml = element.innerHTML;
      element.innerHTML = lang === 'en' ? entry.en : element.dataset.zhHtml;
    });
  };

  const apply = (lang) => {
    const next = lang === 'en' ? 'en' : 'zh';
    document.documentElement.lang = next === 'zh' ? 'zh-CN' : 'en';
    document.documentElement.dataset.lang = next;
    applyHtml(next);
    applyText(document.body, next);
    const description = meta.description[next];
    const desc = document.querySelector('meta[name="description"]');
    if (desc) desc.setAttribute('content', description);
    if (next === 'en') document.title = meta.title;
    const toggle = document.querySelector('#lang-toggle');
    if (toggle) {
      toggle.textContent = next === 'zh' ? 'EN' : '中文';
      toggle.setAttribute('aria-label', next === 'zh' ? 'Switch to English' : '切换到中文');
      toggle.setAttribute('lang', next === 'zh' ? 'en' : 'zh-CN');
    }
  };

  const saved = (() => {
    try { return localStorage.getItem('libuvcpp-lang'); } catch (_) { return null; }
  })();
  const browserLanguage = (navigator.languages?.[0] || navigator.language || 'en').toLowerCase();
  const queryLanguage = new URLSearchParams(window.location.search).get('lang');
  const initial = queryLanguage === 'en' || queryLanguage === 'zh'
    ? queryLanguage
    : (saved === 'en' || saved === 'zh'
      ? saved
      : (browserLanguage.startsWith('zh') ? 'zh' : 'en'));

  apply(initial);

  const toggle = document.querySelector('#lang-toggle');
  toggle?.addEventListener('click', () => {
    const next = document.documentElement.dataset.lang === 'zh' ? 'en' : 'zh';
    try { localStorage.setItem('libuvcpp-lang', next); } catch (_) { /* private mode */ }
    apply(next);
  });
})();
