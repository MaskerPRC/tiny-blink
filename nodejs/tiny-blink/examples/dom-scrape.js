/* Scrape a page: wait for what you actually need, then pull structured data
 * out with eval() - no regex over HTML, no headless Chrome.
 *
 *   node examples/dom-scrape.js [url]
 *   (default: the bundled examples/pages/list.html, which fills itself in
 *   over time like an SPA does)
 */
'use strict';
const path = require('path');
const tiny = require('..');

async function main() {
  const url = process.argv[2] || 'file:///' + path.join(__dirname, 'pages', 'list.html').replace(/\\/g, '/');

  // a throw-away profile: cookies + localStorage die with this process
  tiny.init({ dataDir: path.join(require('os').tmpdir(), 'tiny-blink-scrape') });

  const view = new tiny.View({ width: 1024, height: 768 });
  view.on('console', (level, text) => { if (level >= 2) console.log('[page]', text); });
  view.on('loadError', (u, desc, code) => console.log('[load error]', code, desc, u));

  await view.load(url);
  console.log('loaded:', view.title, '|', view.eval('document.documentElement.outerHTML.length'), 'chars of HTML');

  // 1. wait until the late item has been appended
  const items = await view.waitFor(`(function () {
    var items = Array.prototype.map.call(document.querySelectorAll('#list li'), function (li) {
      var a = li.querySelector('a');
      return { text: li.textContent.trim(), href: a && a.href };
    });
    return items.length >= 4 && JSON.stringify(items);
  })()`);
  const list = JSON.parse(items);
  console.log(`\n${list.length} items:`);
  for (const it of list) console.log('  -', it.text, '->', it.href);

  // 2. scroll triggers the lazy section; the pump runs the handler
  view.eval('window.scrollTo(0, document.body.scrollHeight)');
  await view.waitFor('getComputedStyle(document.getElementById("more")).display === "block"');
  console.log('\nlazy section:', view.eval('document.getElementById("more").textContent'));

  // 3. structured extraction straight from the DOM
  const summary = view.eval(`({
    title: document.title,
    links: document.querySelectorAll('a').length,
    scrollHeight: document.documentElement.scrollHeight,
    fonts: getComputedStyle(document.body).fontFamily
  })`);
  console.log('\nsummary:', summary);

  view.close();
  tiny.shutdown();
}

main().catch((e) => {
  console.error(e && e.stack || e);
  process.exit(1);
});
