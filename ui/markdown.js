/* ui/markdown.js — the chat's tiny markdown: escape first, then decorate.
 *
 * An assistant reply is text the model may have copied from a page, an email
 * or a WhatsApp message, so it is hostile HTML. Until 7.32.1 escapeHtml left
 * `"` alone and a link's URL went into href="…" raw: `[x](https://a/"onmouseover="…")`
 * ran script in Funes's origin, which can post «aprobar N» as the person and
 * so undoes the effects gate. Now every quote is escaped, and a link's URL is
 * parsed with new URL(), kept only for http/https, and written back escaped.
 *
 * A classic script in the browser (its functions are globals app.js uses) and
 * a module under node (tests/ui/test_markdown.js).
 */
'use strict';

function escapeHtml(s) {
  return String(s)
    .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;').replace(/'/g, '&#39;');
}

function unescapeHtml(s) {
  return s.replace(/&lt;/g, '<').replace(/&gt;/g, '>').replace(/&quot;/g, '"')
          .replace(/&#39;/g, "'").replace(/&amp;/g, '&');
}

// The href for a link the text names, or null: an absolute http(s) URL as the
// URL parser reads it (which percent-encodes quotes and spaces), escaped again
// for the attribute.
function safeHref(escapedUrl) {
  let u;
  try { u = new URL(unescapeHtml(escapedUrl)); } catch (e) { return null; }
  if (u.protocol !== 'http:' && u.protocol !== 'https:') return null;
  return escapeHtml(u.href);
}

function renderMarkdown(text) {
  let html = escapeHtml(text);
  // fenced code blocks
  html = html.replace(/```([\s\S]*?)```/g,
    (_, code) => '<pre><code>' + code.replace(/^\w*\n/, '') + '</code></pre>');
  html = html.replace(/`([^`\n]+)`/g, '<code>$1</code>');
  html = html.replace(/\*\*([^*\n]+)\*\*/g, '<strong>$1</strong>');
  html = html.replace(/(^|\s)\*([^*\n]+)\*(?=\s|[.,;:!?]|$)/g, '$1<em>$2</em>');
  html = html.replace(/\[([^\]\n]+)\]\((https?:\/\/[^)\s]+)\)/g, (whole, label, url) => {
    const href = safeHref(url);
    if (!href) return whole;
    return '<a href="' + href + '" target="_blank" rel="noopener noreferrer">' + label + '</a>';
  });
  return html;
}

if (typeof module !== 'undefined' && module.exports)
  module.exports = { escapeHtml, renderMarkdown, safeHref };
