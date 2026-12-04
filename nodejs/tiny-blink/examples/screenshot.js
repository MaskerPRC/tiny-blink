/* The smallest useful program: load a page, save what it looks like.
 *
 *   node examples/screenshot.js [url] [out.png]
 */
'use strict';
const fs = require('fs');
const path = require('path');
const tiny = require('..');

async function main() {
  const url = process.argv[2] || 'data:text/html;charset=utf-8,' + encodeURIComponent(`<!doctype html>
<html><head><meta charset="utf-8"><style>
  body { margin: 0; font: 16px/1.5 "Microsoft YaHei", Arial, sans-serif; background: #f6f7fb; color: #222; }
  .card { margin: 40px auto; width: 420px; padding: 32px; background: #fff; border-radius: 12px;
          box-shadow: 0 8px 30px rgba(0,0,0,.12); }
  h1 { margin: 0 0 8px; font-size: 28px; color: #1d4ed8; }
  button { margin-top: 16px; padding: 8px 18px; font-size: 15px; border: 0; border-radius: 6px;
           background: #1d4ed8; color: #fff; cursor: pointer; }
  #out { margin-top: 12px; color: #16a34a; font-weight: 600; }
</style></head>
<body><div class="card">
  <h1>Hello from tiny-blink</h1>
  <div id="ua"></div>
  <div>Blink 49 + V8 4.9, running inside <code>node.exe</code>.</div>
  <button id="btn">click me</button><div id="out"></div>
</div>
<script>
  document.getElementById('ua').textContent = 'user agent: ' + navigator.userAgent.slice(0, 40) + '...';
  window.clicked = 0;
  document.getElementById('btn').onclick = function () {
    document.getElementById('out').textContent = 'clicked ' + (++window.clicked) + ' time(s)';
    // window.host is a function Node bound (synchronous, JSON both ways)
    window.host && window.host({ cmd: 'ping', clicked: window.clicked });
  };
</script></body></html>`);
  const out = process.argv[3] || path.join(process.cwd(), 'screenshot.png');

  console.log('tiny-blink', `${tiny.version.major}.${tiny.version.minor}.${tiny.version.patch}${tiny.version.tag}`,
    '| node', process.version, '| N-API', tiny.version.nodeApi);

  const view = new tiny.View({ width: 960, height: 540 });
  view.on('console', (level, text, source, line) => console.log('[page]', text));
  view.on('title', (t) => console.log('[title]', t));

  await view.load(url);
  console.log('loaded:', view.url.slice(0, 48) + '...', view.width + 'x' + view.height,
    'css px @', view.deviceScaleFactor + 'x');

  // the page can call us synchronously: window.host(message) -> returns a JSON value
  view.bind('host', (msg) => {
    console.log('[page -> node]', JSON.stringify(msg));
    return { ok: true, by: 'node' };
  });

  // click the button (CSS pixels)
  const r = view.eval('(function(){ var b = document.getElementById("btn").getBoundingClientRect(); return [b.left + b.width / 2, b.top + b.height / 2]; })()');
  view.click(r[0], r[1]);
  console.log('[node -> page] clicked =', view.eval('window.clicked'), '| button text:', view.eval('document.getElementById("out").textContent'));

  const png = view.toPNG();
  fs.writeFileSync(out, png);
  console.log('wrote', out, (png.length / 1024).toFixed(1) + ' KB');

  view.close();
  tiny.shutdown();
}

main().catch((e) => {
  console.error(e && e.stack || e);
  process.exit(1);
});
