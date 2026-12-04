/* The DevTools protocol (CDP) is a first-class interface: the same session
 * the DevTools front-end and puppeteer use. This shows the promise based
 * send()/on() wrapper, a screenshot through CDP, and remote debugging.
 *
 *   node examples/devtools.js [url]
 */
'use strict';
const fs = require('fs');
const path = require('path');
const tiny = require('..');

async function main() {
  const url = process.argv[2] || 'file:///' + path.join(__dirname, 'pages', 'list.html').replace(/\\/g, '/');

  // remote debugging must be on before the first view exists; port 0 = pick one
  tiny.init({ remoteDebuggingPort: 0 });

  const view = new tiny.View({ width: 1024, height: 768 });
  const cdp = view.devtools();

  // protocol events are EventEmitter events named by method. M49 reports
  // console output as Console.messageAdded (enabled together with Runtime);
  // the session also emits the modern Runtime.consoleAPICalled for it
  cdp.on('Console.messageAdded', (p) => console.log('[console.' + p.message.level + ']', p.message.text, p.message.url ? `(${p.message.url}:${p.message.line})` : ''));
  cdp.on('Network.responseReceived', (p) => console.log('[response]', p.response.status, p.response.url.slice(0, 60)));
  cdp.on('Page.loadEventFired', () => console.log('[event] Page.loadEventFired'));

  await cdp.send('Runtime.enable');
  await cdp.send('Network.enable');
  await cdp.send('Page.enable');
  await cdp.send('DOM.enable');

  await view.load(url);

  // evaluate through CDP - the puppeteer way
  const { result } = await cdp.send('Runtime.evaluate', { expression: 'document.title', returnByValue: true });
  console.log('\nRuntime.evaluate ->', result.value);

  // walk the DOM by node ids
  const { root } = await cdp.send('DOM.getDocument', { depth: -1 });
  const first = await cdp.send('DOM.querySelector', { nodeId: root.nodeId, selector: '#list li a' });
  const { attributes } = await cdp.send('DOM.getAttributes', { nodeId: first.nodeId });
  console.log('first link:', attributes[attributes.indexOf('href') + 1]);

  // style: CDP can emulate what a device would do
  await cdp.send('Emulation.setDeviceMetricsOverride', { width: 375, height: 667, deviceScaleFactor: 2, mobile: true });
  const shot = await cdp.send('Page.captureScreenshot', { format: 'png' });
  const file = path.join(process.cwd(), 'devtools-shot.png');
  fs.writeFileSync(file, Buffer.from(shot.data, 'base64'));
  console.log('screenshot via Page.captureScreenshot ->', file);
  await cdp.send('Emulation.clearDeviceMetricsOverride');

  // page script can be paused: Debugger domain + a paused listener that resumes
  cdp.on('Debugger.paused', (p) => {
    console.log('[paused]', p.callFrames[0].functionName, p.callFrames[0].location);
    cdp.send('Debugger.resume').catch(() => {});
  });
  await cdp.send('Debugger.enable');
  await cdp.send('Runtime.evaluate', { expression: 'debugger; 1 + 1', returnByValue: true });
  await cdp.send('Debugger.disable');

  // a full DevTools window (Elements, Console, Sources...) for any view
  //   view.openDevTools();

  // or attach Chrome's own front-end: chrome://inspect -> Configure... -> 127.0.0.1:<port>
  const addr = tiny.remoteDebuggingAddress();
  console.log('\nremote debugging: http://' + addr + '/json/list');
  console.log('  webSocketDebuggerUrl:', view.remoteDebuggingUrl());
  console.log('  (puppeteer.connect({ browserWSEndpoint: ... }) speaks to the page target)');

  view.close();
  tiny.shutdown();
}

main().catch((e) => {
  console.error(e && e.stack || e);
  process.exit(1);
});
