/* tiny-blink DevTools theme loader.
 *
 * The built-in DevTools window renders the Blink 49 DevTools front-end. This
 * file is what lets its look follow the current Chrome DevTools without
 * touching the front-end itself: the kernel runs it right after inspector.js
 * when it sits next to inspector.html in the front-end folder (put there by
 * tools/package.py from tools/devtools_theme), it reads tiny_theme.css and
 * adds that style sheet to every tree scope the front-end creates - the
 * document and each shadow root.
 *
 * The hook is WebInspector.appendStyle(node, cssFile): every style sheet the
 * front-end hands out goes through it, for shadow roots (the widgets) as well
 * as for single elements (a console message). The sheet is added once per
 * scope.
 *
 * Where the sheet ends up does not matter, because every selector is given
 * three classes more weight than it is written with - ":not()" of a class no
 * element carries, which is always true - so a rule here beats the
 * front-end's rules for the same elements, wherever in its sheets they are
 * and including the front-end's own dark-theme rules, which are written with
 * two or three classes more than the light ones. What the front-end marks
 * !important has to be marked !important here too.
 *
 * Written for Blink 49: ES5, no fetch, no Proxy.
 */
(function () {
  var css = '';
  try {
    var request = new XMLHttpRequest();
    request.open('GET', 'tiny_theme.css', false);
    request.send(null);
    css = request.responseText || '';
  } catch (e) {
    return;
  }
  if (!css) return;

  var DOCUMENT_NODE = 9;
  var SHADOW_ROOT_NODE = 11;
  var BOOST = ':not(.tiny-theme)';
  var SHEET = boosted(css);

  /* Blink 49 has no Node.getRootNode(): walk up to the nearest element whose
   * shadow root holds the node (the front-end's roots are open) */
  function treeScope(node) {
    if (!node) return null;
    if (node.nodeType === SHADOW_ROOT_NODE || node.nodeType === DOCUMENT_NODE) return node;
    if (node.getRootNode) return node.getRootNode();
    for (var ancestor = node.parentNode; ancestor; ancestor = ancestor.parentNode) {
      /* (a light-DOM child of a host is not in that host's shadow tree) */
      if (ancestor.nodeType === 1 && ancestor.shadowRoot && ancestor.shadowRoot.contains(node))
        return ancestor.shadowRoot;
    }
    return node.ownerDocument || document;
  }

  function addTheme(scope) {
    var target = scope.nodeType === DOCUMENT_NODE ? scope.head : scope;
    if (!target) return;
    var style = document.createElement('style');
    style.type = 'text/css';
    style.setAttribute('data-tiny-theme', 'true');
    style.textContent = SHEET;
    target.appendChild(style);
    scope.__tinyThemeStyle = style;
  }

  /* scope roots, the dark scheme's tokens and scrollbar parts are left as
     written (Blink 49 does not match :host-context(...) with anything chained
     after it, and the dark tokens need no help: they outrank :host as they are) */
  function boost(selector) {
    var s = selector.replace(/^\s+|\s+$/g, '');
    if (/^(:root|:host)/.test(s) || /::(-webkit-[a-z-]+|selection)/.test(s)) return selector;
    /* before the pseudo-element, if the rule is about one (":before" is still
       written with one colon in places) */
    var at = s.search(/::|:(before|after|first-line|first-letter)$/);
    var head = at >= 0 ? s.slice(0, at) : s;
    return head + BOOST + BOOST + BOOST + (at >= 0 ? s.slice(at) : '');
  }

  /* every selector of every rule: see BOOST */
  function boosted(text) {
    text = text.replace(/\/\*[\s\S]*?\*\//g, '');
    var out = '';
    var at = 0;
    while (at < text.length) {
      var open = text.indexOf('{', at);
      if (open < 0) break;
      var head = text.slice(at, open);
      var depth = 1;
      var i = open + 1;
      for (; i < text.length && depth > 0; ++i) {
        if (text.charAt(i) === '{') ++depth;
        else if (text.charAt(i) === '}') --depth;
      }
      var body = text.slice(open, i);
      out += /^\s*@/.test(head) ? head + body : head.split(',').map(boost).join(',') + body;
      at = i;
    }
    return out + text.slice(at);
  }

  function install() {
    var appendStyle = WebInspector.appendStyle;
    WebInspector.appendStyle = function (node, cssFile) {
      var result = appendStyle.call(WebInspector, node, cssFile);
      try {
        var scope = treeScope(node);
        if (scope && !scope.__tinyThemeStyle) addTheme(scope);
      } catch (e) {
        /* the look must never get in the way of the tool */
      }
      return result;
    };
  }

  if (typeof WebInspector !== 'undefined' && typeof WebInspector.appendStyle === 'function') {
    install();
    return;
  }
  /* inspector.js should have run already; wait a little longer if it has not */
  var tries = 0;
  function retry() {
    if (typeof WebInspector !== 'undefined' && typeof WebInspector.appendStyle === 'function') install();
    else if (++tries < 100) setTimeout(retry, 5);
  }
  retry();
})();
