// tests/ui/test_markdown.js — the chat's markdown renderer (ui/markdown.js)
// under node. An assistant reply can carry text copied from a page or an
// email; nothing in it may become an attribute or an element of its own.
'use strict';

const path = require('path');
const assert = require('assert');
const M = require(path.join(__dirname, '../../ui/markdown.js'));

let failures = 0;
function test(name, fn) {
  try { fn(); console.log('  ok: ' + name); }
  catch (e) { failures++; console.log('  FAIL: ' + name + ' — ' + e.message); }
}

// Every attribute the renderer may write, by name. Anything else (onmouseover,
// style, …) in the output is an injection.
function attributes(html) {
  const out = [];
  for (const tag of html.match(/<[a-z][^>]*>/g) || []) {
    // the way a browser tokenizes it: whitespace between attributes is optional
    let rest = tag.slice(1, -1).replace(/^[a-z]+/, '');
    let m;
    while ((m = rest.match(/^\s*([^\s=>"'\/]+)(?:=("[^"]*"|'[^']*'|[^\s>]*))?/)) && m[0].length) {
      out.push(m[1]);
      rest = rest.slice(m[0].length);
    }
  }
  return out;
}

test('escapeHtml escapes both quotes', () => {
  assert.strictEqual(M.escapeHtml(`<a href="x" title='y'>&`),
    '&lt;a href=&quot;x&quot; title=&#39;y&#39;&gt;&amp;');
});

test('a plain link renders', () => {
  const h = M.renderMarkdown('see [the docs](https://example.com/a?b=1&c=2)');
  assert.strictEqual(h,
    'see <a href="https://example.com/a?b=1&amp;c=2" target="_blank" rel="noopener noreferrer">the docs</a>');
});

test('a quote in the URL cannot open an attribute (the 2026-12-14 review payload)', () => {
  const payload = `[x](https://a.com/"style="position:fixed;inset:0"onmouseover="fetch('/api/chat',{method:'POST'})")`;
  const h = M.renderMarkdown(payload);
  for (const a of attributes(h))
    assert.ok(['href', 'target', 'rel'].includes(a), 'unexpected attribute ' + a + ' in ' + h);
});

test('single quotes and angle brackets in a URL stay inside href', () => {
  const h = M.renderMarkdown(`[x](https://a.com/'><img src=x onerror=alert(1)>)`);
  assert.ok(!/<img/.test(h), h);
  for (const a of attributes(h)) assert.ok(['href', 'target', 'rel'].includes(a), h);
});

test('a raw tag in prose is text', () => {
  const h = M.renderMarkdown('<script>alert(1)</script> and <img src=x onerror=alert(1)>');
  assert.ok(!/<script|<img/.test(h), h);
});

test('only http and https become links', () => {
  assert.strictEqual(M.safeHref('javascript:alert(1)'), null);
  assert.strictEqual(M.safeHref('data:text/html,hi'), null);
  assert.strictEqual(M.safeHref('https://ok.example/'), 'https://ok.example/');
  // the regex already requires http(s)://, so a javascript: link stays text
  const h = M.renderMarkdown('[x](javascript:alert(1))');
  assert.ok(!/<a /.test(h), h);
});

test('bold, code and emphasis still render, escaped inside', () => {
  const h = M.renderMarkdown('**bold "x"** and `a<b` and *it*');
  assert.strictEqual(h, '<strong>bold &quot;x&quot;</strong> and <code>a&lt;b</code> and <em>it</em>');
});

if (failures) { console.log(failures + ' failure(s)'); process.exit(1); }
console.log('all markdown tests passed');
