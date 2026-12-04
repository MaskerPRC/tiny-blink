/* A native window: the kernel's window layer paints and pumps it; you give
 * it a page and functions the page can call. Close the window to end.
 *
 *   node examples/window.js [url]
 */
'use strict';
const path = require('path');
const tiny = require('..');

const PAGE = `<!doctype html>
<meta charset="utf-8"><title>tiny-blink window</title>
<style>
  body { font: 15px/1.6 "Microsoft YaHei", Arial, sans-serif; margin: 32px; color: #1f2937; background: #fafafa; }
  h1 { font-size: 22px; margin: 0 0 12px; }
  button { padding: 8px 16px; border: 0; border-radius: 6px; background: #1d4ed8; color: #fff; font-size: 15px; cursor: pointer; }
  pre { background: #f1f5f9; padding: 12px; border-radius: 8px; min-height: 2em; }
</style>
<h1>A Win32 window owned by node.exe</h1>
<p>This page is Blink 49 inside <code>tiny_full.dll</code>; the window, the
painting, input, IME, context menus and tooltips come from the kernel.</p>
<button id="b">read a file from node</button>
<button id="c">close the window</button>
<pre id="out">ready</pre>
<script>
  document.getElementById('b').onclick = function () {
    // window.readFile is a Node function bound below (synchronous, JSON both ways)
    var r = window.readFile('C:\\\\Windows\\\\win.ini');
    document.getElementById('out').textContent = r.ok ? r.text.slice(0, 300) : 'error: ' + r.error;
  };
  document.getElementById('c').onclick = function () { window.closeByNode(); };
  document.body.oncontextmenu = function (e) { e.preventDefault(); };
</script>`;

async function main() {
  const url = process.argv[2];
  const win = new tiny.Window({ width: 860, height: 520, title: 'tiny-blink · window example' });
  const view = win.view;

  // the page calls these synchronously; run them like any Node code
  view.bind('readFile', (file) => {
    try {
      return { ok: true, text: require('fs').readFileSync(file, 'utf8') };
    } catch (e) {
      return { ok: false, error: String(e.message) };
    }
  });
  view.bind('closeByNode', () => { setTimeout(() => win.close(), 0); });

  view.on('title', (t) => win.setTitle(t + ' - tiny-blink'));
  view.on('contextMenu', (m) => console.log('[context menu]', m.items.map((i) => i.label).filter(Boolean).join(' | ')));
  win.on('closed', () => {
    console.log('window closed');
    tiny.shutdown();
  });

  win.show();
  if (url) await view.load(url); else await view.loadHTML(PAGE);
  console.log('window open: hwnd', win.handle.toString(16), '| view', view.width + 'x' + view.height, 'css px');
  console.log('close the window (or its second button) to exit');
}

main().catch((e) => {
  console.error(e && e.stack || e);
  process.exit(1);
});
