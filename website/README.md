# libuvcpp website

`website/` is the source for the project landing page at
<https://antruly.github.io/libuvcpp/>.

It is intentionally dependency-free: one HTML file, one CSS file and the small JavaScript files
for the 3D sample carousel. The page uses the repository logo assets in `media/`, links to
the generated developer guide under `/guide/`, and keeps `packages.html` for the
APT/RPM installation notes that used to live at the site root.

`website.yml` publishes the root page on a `v*` tag or by manual dispatch. It
uses the same `gh-pages-publish` concurrency group as the documentation workflow,
so the landing page and the guide cannot race each other when both run for a
release. The workflow only replaces `index.html`, `packages.html`, `site.css`, `site.js`,
`code-samples.js`, `code-widget.js` and `media/`; `/guide/`, `/apt/` and `/rpm/` are left untouched.

Local preview:

```bash
python3 -m http.server 4173 --directory website
```

Then open <http://localhost:4173/>.
