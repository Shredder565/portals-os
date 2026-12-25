// prelude.js - the part of the browser's objects that is written in JavaScript itself.
// tools/mkjs.py makes prelude.h of it. Runs once per page before its first script; __h holds the
// native helpers of jsdom.c. Names that begin with \x01 are internal ones of the objects.
(() => {
'use strict';
const h = __h, G = globalThis, D = G.document, own = Object.defineProperty, P = c => c.prototype;
delete G.__h;
const hide = (o, k, v) => own(o, k, { value: v, writable: true, configurable: true });
const put = (o, m) => { for (const k of Object.getOwnPropertyNames(m)) { const d = Object.getOwnPropertyDescriptor(m, k); if (!d.get && !d.set) d.enumerable = false; own(o, k, d); } };
const glob = m => { for (const k in m) hide(G, k, m[k]); };
const node = x => typeof x === 'object' && x instanceof Node ? x : D.createTextNode(x);
const frag = l => { if (l.length === 1) return node(l[0]); const f = D.createDocumentFragment(); for (const x of l) f.appendChild(node(x)); return f; };

class DOMException extends Error { constructor(m = '', n = 'Error') { super(m); hide(this, 'name', n); hide(this, 'code', { AbortError: 20, NotFoundError: 8, SyntaxError: 12, SecurityError: 18 }[n] || 0); } }
glob({ window: G, self: G, top: G, parent: G, frames: G, length: 0, name: '', closed: false, opener: null, status: '', DOMException, isSecureContext: true, crossOriginIsolated: false });

// ---- nodes
put(P(Node), {
  hasChildNodes() { return !!this.firstChild; },
  getRootNode() { let n = this; while (n.parentNode) n = n.parentNode; return n; },
  isSameNode(o) { return this === o; },
  isEqualNode(o) { return !!o && this.nodeType === o.nodeType && (this.nodeType === 1 ? this.outerHTML === o.outerHTML : this.textContent === o.textContent); },
  normalize() { let c = this.firstChild; while (c) { const n = c.nextSibling; if (c.nodeType === 3) { if (!c.data) c.remove(); else if (n && n.nodeType === 3) { c.data += n.data; n.remove(); continue; } } else c.normalize(); c = n; } },
  append(...l) { if (l.length) this.appendChild(frag(l)); },
  prepend(...l) { if (l.length) this.insertBefore(frag(l), this.firstChild); },
  before(...l) { if (this.parentNode) this.parentNode.insertBefore(frag(l), this); },
  after(...l) { if (this.parentNode) this.parentNode.insertBefore(frag(l), this.nextSibling); },
  replaceWith(...l) { const p = this.parentNode; if (!p) return; const m = D.createComment(''); p.replaceChild(m, this); if (l.length) p.insertBefore(frag(l), m); m.remove(); },
  replaceChildren(...l) { this.textContent = ''; if (l.length) this.appendChild(frag(l)); },
  get namespaceURI() { return this.nodeType === 1 ? 'http://www.w3.org/1999/xhtml' : null; },
});
for (const [k, v] of Object.entries({ ELEMENT_NODE: 1, ATTRIBUTE_NODE: 2, TEXT_NODE: 3, COMMENT_NODE: 8, DOCUMENT_NODE: 9, DOCUMENT_TYPE_NODE: 10, DOCUMENT_FRAGMENT_NODE: 11, DOCUMENT_POSITION_PRECEDING: 2, DOCUMENT_POSITION_FOLLOWING: 4, DOCUMENT_POSITION_CONTAINS: 8, DOCUMENT_POSITION_CONTAINED_BY: 16 })) { hide(Node, k, v); hide(P(Node), k, v); }
put(P(CharacterData), {
  get length() { return this.data.length; },
  appendData(s) { this.data += s; }, substringData(a, n) { return this.data.substr(a, n); }, deleteData(a, n) { this.replaceData(a, n, ''); }, insertData(a, s) { this.replaceData(a, 0, s); },
  replaceData(a, n, s) { const d = this.data; this.data = d.slice(0, a) + s + d.slice(a + n); },
});
put(P(Text), { get wholeText() { return this.data; }, splitText(i) { const t = D.createTextNode(this.data.slice(i)); this.data = this.data.slice(0, i); if (this.parentNode) this.parentNode.insertBefore(t, this.nextSibling); return t; } });
put(P(NodeList), { item(i) { return this[i] || null; }, namedItem(n) { return this.find(e => e.id === n || e.getAttribute('name') === n) || null; } });

class DOMRect {
  constructor(x = 0, y = 0, w = 0, hh = 0) { this.x = x; this.y = y; this.width = w; this.height = hh; this.left = x; this.top = y; this.right = x + w; this.bottom = y + hh; }
  toJSON() { return { ...this }; }
}
const urlpart = k => ({ get() { const s = this.getAttribute('href'); if (!('href' in this) || s === null) return k === 'protocol' ? ':' : ''; try { return new URL(s, D.baseURI)[k]; } catch (e) { return ''; } }, set(v) { try { const u = new URL(this.href); u[k] = v; this.href = u.href; } catch (e) { } }, configurable: true });
for (const k of ['protocol', 'host', 'hostname', 'port', 'pathname', 'search', 'hash', 'origin']) own(P(HTMLAnchorElement), k, urlpart(k));
put(P(HTMLAnchorElement), { toString() { return this.href; } });
put(P(Element), {
  getBoundingClientRect() { return new DOMRect(...this['\x01rect']()); },
  getClientRects() { const r = this.getBoundingClientRect(); return r.width || r.height ? [r] : []; },
  get attributes() { const l = this['\x01attrs']().map(([name, value]) => ({ name, value, localName: name, nodeName: name, nodeValue: value, specified: true })); l.getNamedItem = n => l.find(a => a.name === n) || null; l.item = i => l[i] || null; return l; },
  getAttributeNode(n) { return this.attributes.getNamedItem(n); },
  hasAttributes() { return this.getAttributeNames().length > 0; },
  getAttributeNS(_, n) { return this.getAttribute(n); }, setAttributeNS(_, n, v) { this.setAttribute(n, v); }, removeAttributeNS(_, n) { this.removeAttribute(n); }, hasAttributeNS(_, n) { return this.hasAttribute(n); },
  insertAdjacentElement(w, e) { switch (String(w).toLowerCase()) { case 'beforebegin': this.before(e); break; case 'afterbegin': this.prepend(e); break; case 'beforeend': this.append(e); break; case 'afterend': this.after(e); break; default: throw new DOMException('Not a position', 'SyntaxError'); } return e; },
  insertAdjacentText(w, t) { this.insertAdjacentElement(w, D.createTextNode(t)); },
  scrollTo(x, y) { if (typeof x === 'object') { y = x.top; x = x.left; } if (x !== undefined) this.scrollLeft = x; if (y !== undefined) this.scrollTop = y; },
  scrollBy(x, y) { if (typeof x === 'object') { y = x.top || 0; x = x.left || 0; } this.scrollLeft += x; this.scrollTop += y; },
  get tabIndex() { const t = this.getAttribute('tabindex'); return t !== null ? +t || 0 : /^(A|BUTTON|INPUT|SELECT|TEXTAREA)$/.test(this.tagName) ? 0 : -1; }, set tabIndex(v) { this.setAttribute('tabindex', v); },
  get contentEditable() { return this.getAttribute('contenteditable') || 'inherit'; }, set contentEditable(v) { this.setAttribute('contenteditable', v); }, get isContentEditable() { return false; },
  get shadowRoot() { return null; },
  setSelectionRange(a, b) { this.selectionEnd = b; this.selectionStart = a; }, setRangeText(t) { const a = this.selectionStart, b = this.selectionEnd; this.value = this.value.slice(0, a) + t + this.value.slice(b); },
  animate() { return { finished: Promise.resolve(), cancel() { }, play() { }, pause() { }, finish() { }, addEventListener() { }, onfinish: null }; }, getAnimations() { return []; },
  setPointerCapture() { }, releasePointerCapture() { }, hasPointerCapture() { return false; },
  checkVisibility() { return !!this.offsetParent; },
  checkValidity() { return !this.required || (this.type === 'checkbox' ? this.checked : this.value !== ''); }, reportValidity() { return this.checkValidity(); }, setCustomValidity() { },
  get validity() { const valid = this.checkValidity(); return { valid, valueMissing: !valid }; }, get validationMessage() { return this.checkValidity() ? '' : 'Please fill in this field.'; }, get willValidate() { return true; },
  get valueAsNumber() { return this.value === '' ? NaN : +this.value; }, set valueAsNumber(v) { this.value = v; },
});
const labels = { get labels() { return this.id ? D.querySelectorAll('label[for="' + CSS.escape(this.id) + '"]') : []; } };
put(P(HTMLInputElement), labels); put(P(HTMLSelectElement), labels); put(P(HTMLTextAreaElement), labels);
put(P(HTMLInputElement), { get files() { return this.type === 'file' ? [] : null; }, stepUp(n = 1) { this.value = (+this.value || 0) + n * (+this.step || 1); }, stepDown(n = 1) { this.stepUp(-n); } });
put(P(HTMLSelectElement), {
  get options() { const l = this.querySelectorAll('option'), s = this; hide(l, 'add', (o, b) => s.add(o, b)); hide(l, 'remove', i => s.remove(i)); return l; }, get length() { return this.options.length; }, set length(n) { const o = this.options; while (o.length > n) o.pop().remove(); },
  get selectedOptions() { return this.querySelectorAll('option').filter(o => o.selected); }, add(o, b) { this.insertBefore(o, typeof b === 'number' ? this.options[b] || null : b || null); }, item(i) { return this.options[i] || null; },
  remove(i) { if (i === undefined) { if (this.parentNode) this.parentNode.removeChild(this); } else { const o = this.options[i]; if (o) o.remove(); } },
});
put(P(HTMLFormElement), { get elements() { const f = this, l = D.querySelectorAll('input,select,textarea,button,fieldset,output').filter(e => e.form === f); for (const e of l) for (const k of [e.id, e.name]) if (k && !(k in l)) hide(l, k, e); return l; }, get length() { return this.elements.length; }, checkValidity() { return this.elements.every(e => e.checkValidity()); }, reportValidity() { return this.checkValidity(); } });
put(P(HTMLTableElement), { get rows() { return this.querySelectorAll('tr'); }, get tBodies() { return this.querySelectorAll('tbody'); }, get tHead() { return this.querySelector('thead'); }, insertRow(i = -1) { const r = this.rows, t = D.createElement('tr'); if (i < 0 || i >= r.length) (this.tBodies[0] || this.appendChild(D.createElement('tbody'))).appendChild(t); else r[i].before(t); return t; }, deleteRow(i) { const r = this.rows.at(i); if (r) r.remove(); } });
put(P(HTMLTableRowElement), { get cells() { return this.children; }, get rowIndex() { const t = this.closest('table'); return t ? t.rows.indexOf(this) : -1; }, insertCell(i = -1) { const c = D.createElement('td'); this.insertBefore(c, i < 0 ? null : this.children[i] || null); return c; }, deleteCell(i) { const c = this.children.at(i); if (c) c.remove(); } });
put(P(HTMLTableCellElement), { get cellIndex() { return this.parentNode ? this.parentNode.children.indexOf(this) : -1; } });
put(P(HTMLDialogElement), { show() { this.setAttribute('open', ''); }, showModal() { this.setAttribute('open', ''); }, close(v) { if (!this.open) return; this.removeAttribute('open'); if (v !== undefined) this.returnValue = String(v); this.dispatchEvent(new Event('close')); } });
put(P(HTMLCanvasElement), { getContext() { return null; }, toDataURL() { return 'data:,'; } });
put(P(HTMLIFrameElement), { get contentWindow() { return null; }, get contentDocument() { return null; } });
for (const C of [HTMLVideoElement, HTMLAudioElement]) put(P(C), { play() { return Promise.reject(new DOMException('Sound and video are not supported', 'NotSupportedError')); }, pause() { }, load() { }, canPlayType() { return ''; }, get paused() { return true; } });
put(P(HTMLStyleElement), { get sheet() { return { cssRules: [], insertRule: r => { this.append(r); return 0; }, deleteRule() { }, ownerNode: this }; } });
put(P(HTMLImageElement), { decode() { return this.complete ? Promise.resolve() : new Promise((ok, no) => { this.addEventListener('load', () => ok(), { once: true }); this.addEventListener('error', () => no(new DOMException('The picture is damaged', 'EncodingError')), { once: true }); }); } });
own(P(CSSStyleDeclaration), 'cssText', { get() { return this['\x01text']; }, set(v) { this['\x01settext'](v); }, configurable: true });
put(P(DOMTokenList), { get length() { return this['\x01all']().length; }, item(i) { return this['\x01all']()[i] || null; }, forEach(f, t) { this['\x01all']().forEach((c, i) => f.call(t, c, i, this)); }, supports() { return false; }, [Symbol.iterator]() { return this['\x01all']()[Symbol.iterator](); }, values() { return this['\x01all']().values(); } });
hide(P(DOMTokenList), Symbol.iterator, function () { return this['\x01all']()[Symbol.iterator](); });

const mk = tag => D.createElement(tag);
glob({
  Image: function Image(w, hh) { const i = mk('img'); if (w !== undefined) i.width = w; if (hh !== undefined) i.height = hh; return i; },
  Option: function Option(t = '', v, d, s) { const o = mk('option'); o.text = t; if (v !== undefined) o.value = v; if (d) o.defaultSelected = true; o.selected = !!s; return o; },
  Audio: function Audio() { return mk('audio'); }, DOMRect, DOMRectReadOnly: DOMRect,
  CSS: { escape: s => String(s).replace(/^\d/, c => '\\3' + c + ' ').replace(/[^\w\-\\ \u0080-\uffff]/g, c => '\\' + c), supports: (a, b) => { const t = mk('i'); t.style.cssText = b === undefined ? String(a).replace(/^\(|\)$/g, '') : a + ':' + b; return t.style.length > 0; } },
});
put(P(Document), {
  createElementNS(ns, n) { return /svg|mathml/i.test(ns || '') ? this['\x01foreign'](n) : this.createElement(n); },
  importNode(n, deep) { return n.cloneNode(deep); }, adoptNode(n) { n.remove(); return n; }, createEvent() { return new Event(''); }, hasFocus() { return G['\x01focus']; }, execCommand() { return false; }, queryCommandSupported() { return false; }, open() { return this; }, close() { }, getSelection: () => G.getSelection(),
  createAttribute(name) { return { name, value: '' }; }, createRange() { return new Range(); }, elementsFromPoint(x, y) { const l = []; let e = this.elementFromPoint(x, y); while (e) { l.push(e); e = e.parentElement; } return l; },
  createTreeWalker(root, what = -1, f) { const ok = n => (what >> (n.nodeType - 1) & 1) && (!f || (f.acceptNode ? f.acceptNode(n) : f(n)) === 1); const nx = n => { if (n.firstChild) return n.firstChild; while (n && n !== root && !n.nextSibling) n = n.parentNode; return n && n !== root ? n.nextSibling : null; }; return { root, currentNode: root, nextNode() { let n = this.currentNode; while ((n = nx(n))) if (ok(n)) return this.currentNode = n; return null; } }; },
  get forms() { return this.getElementsByTagName('form'); }, get images() { return this.getElementsByTagName('img'); }, get scripts() { return this.getElementsByTagName('script'); }, get links() { return this.querySelectorAll('a[href],area[href]'); }, get styleSheets() { return []; }, get adoptedStyleSheets() { return []; }, get all() { return this.getElementsByTagName('*'); },
  get defaultView() { return G; }, get characterSet() { return 'UTF-8'; }, get charset() { return 'UTF-8'; }, get contentType() { return 'text/html'; }, get hidden() { return false; }, get visibilityState() { return 'visible'; }, get domain() { return location.hostname; }, get location() { return location; }, set location(v) { location.href = v; }, get dir() { return this.documentElement.dir; }, set dir(v) { this.documentElement.dir = v; },
  get fonts() { return { ready: Promise.resolve(), load: () => Promise.resolve([]), check: () => true, addEventListener() { } }; }, get doctype() { return this.childNodes.find(n => n.nodeType === 10) || null; }, get implementation() { return { hasFeature: () => true, createHTMLDocument: () => { const b = mk('body'); return { body: b, createElement: mk, documentElement: b, head: mk('head'), querySelector: s => b.querySelector(s), querySelectorAll: s => b.querySelectorAll(s) }; } }; }, get fullscreenElement() { return null; },
});
hide(P(Document), 'createNodeIterator', P(Document).createTreeWalker);
class Range {
  constructor() { this.startContainer = this.endContainer = D; this.startOffset = this.endOffset = 0; this.collapsed = true; this.commonAncestorContainer = D; }
  selectNode(n) { this.n = n; this.commonAncestorContainer = n; } selectNodeContents(n) { this.selectNode(n); } setStart(n, o) { this.startContainer = n; this.startOffset = o; this.n = n; } setEnd(n, o) { this.endContainer = n; this.endOffset = o; } setStartBefore() { } setEndAfter() { } collapse() { } cloneRange() { return new Range(); } detach() { }
  createContextualFragment(s) { const t = mk('template'); t.innerHTML = s; return t.content; }
  getBoundingClientRect() { const n = this.n; return n && n.getBoundingClientRect ? n.getBoundingClientRect() : new DOMRect(); } getClientRects() { return [this.getBoundingClientRect()]; } deleteContents() { if (this.n) this.n.textContent = ''; } toString() { return this.n ? this.n.textContent : ''; }
}
class DOMParser { parseFromString(s) { const b = mk('body'); b.innerHTML = s; return { body: b, documentElement: b, querySelector: q => b.querySelector(q), querySelectorAll: q => b.querySelectorAll(q), getElementById: i => b.querySelector('#' + CSS.escape(i)), getElementsByTagName: t => b.getElementsByTagName(t) }; } }
class XMLSerializer { serializeToString(n) { return n.outerHTML || n.textContent; } }
glob({ Range, DOMParser, XMLSerializer, NodeFilter: { FILTER_ACCEPT: 1, FILTER_REJECT: 2, FILTER_SKIP: 3, SHOW_ALL: -1, SHOW_ELEMENT: 1, SHOW_TEXT: 4, SHOW_COMMENT: 128 } });

// ---- events
class UIEvent extends Event { } class MouseEvent extends UIEvent { } class CustomEvent extends Event { constructor(t, o) { super(t, o); if (!('detail' in this)) this.detail = null; } }
class Named extends UIEvent { getModifierState() { return false; } }
glob({ UIEvent, MouseEvent, CustomEvent, KeyboardEvent: class KeyboardEvent extends Named { }, FocusEvent: class FocusEvent extends UIEvent { }, InputEvent: class InputEvent extends UIEvent { }, WheelEvent: class WheelEvent extends MouseEvent { }, PointerEvent: class PointerEvent extends MouseEvent { }, TouchEvent: class TouchEvent extends UIEvent { }, SubmitEvent: class SubmitEvent extends Event { }, MessageEvent: class MessageEvent extends Event { }, ProgressEvent: class ProgressEvent extends Event { }, ErrorEvent: class ErrorEvent extends Event { }, HashChangeEvent: class HashChangeEvent extends Event { }, PopStateEvent: class PopStateEvent extends Event { }, StorageEvent: class StorageEvent extends Event { }, TransitionEvent: class TransitionEvent extends Event { }, AnimationEvent: class AnimationEvent extends Event { } });
put(P(Event), { composedPath() { const l = []; let n = this.target; while (n) { l.push(n); n = n.parentNode; } if (l.at(-1) === D) l.push(G); return l; }, NONE: 0, CAPTURING_PHASE: 1, AT_TARGET: 2, BUBBLING_PHASE: 3 });
class AbortSignal extends EventTarget {
  aborted = false; reason = undefined; onabort = null;
  throwIfAborted() { if (this.aborted) throw this.reason; }
  static abort(r) { const c = new AbortController(); c.abort(r); return c.signal; }
  static timeout(ms) { const c = new AbortController(); setTimeout(() => c.abort(new DOMException('Too slow', 'TimeoutError')), ms); return c.signal; }
}
class AbortController { signal = new AbortSignal(); abort(r) { const s = this.signal; if (s.aborted) return; s.aborted = true; s.reason = r === undefined ? new DOMException('Aborted', 'AbortError') : r; s.dispatchEvent(new Event('abort')); } }
glob({ AbortSignal, AbortController });
hide(G, '\x01abortrm', (sig, target, type, fn, cap) => { sig.addEventListener('abort', () => target.removeEventListener(type, fn, cap)); });

// ---- addresses
const esc = s => encodeURIComponent(s).replace(/%20/g, '+').replace(/[!'()~]/g, c => '%' + c.charCodeAt(0).toString(16).toUpperCase());
const une = s => { s = s.replace(/\+/g, ' '); try { return decodeURIComponent(s); } catch (e) { return s; } };
class URLSearchParams {
  #l = []; #u = null;
  constructor(i = '', u = null) {
    if (i && typeof i === 'object') { if (i[Symbol.iterator]) for (const [k, v] of i) this.#l.push([String(k), String(v)]); else for (const k of Object.keys(i)) this.#l.push([k, String(i[k])]); }
    else for (const p of String(i).replace(/^\?/, '').split('&')) if (p) { const e = p.indexOf('='); this.#l.push(e < 0 ? [une(p), ''] : [une(p.slice(0, e)), une(p.slice(e + 1))]); }
    this.#u = u;
  }
  #done() { if (this.#u) this.#u(this.toString()); }
  get size() { return this.#l.length; }
  get(k) { const e = this.#l.find(e => e[0] === String(k)); return e ? e[1] : null; } getAll(k) { return this.#l.filter(e => e[0] === String(k)).map(e => e[1]); } has(k) { return this.#l.some(e => e[0] === String(k)); }
  append(k, v) { this.#l.push([String(k), String(v)]); this.#done(); } delete(k) { this.#l = this.#l.filter(e => e[0] !== String(k)); this.#done(); }
  set(k, v) { const e = this.#l.find(e => e[0] === String(k)); if (!e) { this.append(k, v); return; } e[1] = String(v); this.#l = this.#l.filter(x => x === e || x[0] !== String(k)); this.#done(); }
  sort() { this.#l.sort((a, b) => a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0); this.#done(); }
  forEach(f, t) { for (const [k, v] of this.#l) f.call(t, v, k, this); }
  keys() { return this.#l.map(e => e[0]).values(); } values() { return this.#l.map(e => e[1]).values(); } entries() { return this.#l.map(e => [...e]).values(); } [Symbol.iterator]() { return this.entries(); }
  toString() { return this.#l.map(e => esc(e[0]) + '=' + esc(e[1])).join('&'); }
}
const DEF = { 'http:': '80', 'https:': '443', 'ftp:': '21', 'ws:': '80', 'wss:': '443' };
class URL {
  #h; #p; #q;
  constructor(u, b) { const r = h.url(String(u), b === undefined ? undefined : String(b)); if (r === null) throw new TypeError('Invalid URL: ' + u); this.#set(r); }
  #set(r) { this.#h = r; const m = /^([a-z][a-z0-9+.-]*:)(?:\/\/(?:([^\/?#@]*)@)?(\[[^\]]*\]|[^\/?#:]*)(?::(\d+))?)?([^?#]*)(\?[^#]*)?(#.*)?$/is.exec(r) || []; this.#p = { protocol: m[1] || '', auth: m[2] || '', hostname: m[3] || '', port: m[4] || '', pathname: m[5] || '', search: m[6] && m[6] !== '?' ? m[6] : '', hash: m[7] && m[7] !== '#' ? m[7] : '', sl: /^[^:]*:\/\//.test(r) }; }
  #make(k, v) { const p = { ...this.#p, [k]: v }, r = h.url(p.protocol + (p.sl ? '//' + (p.auth ? p.auth + '@' : '') + p.hostname + (p.port ? ':' + p.port : '') : '') + p.pathname + p.search + p.hash); if (r !== null) this.#set(r); this.#q = undefined; }
  get href() { return this.#h; } set href(v) { const r = h.url(String(v)); if (r === null) throw new TypeError('Invalid URL'); this.#set(r); this.#q = undefined; }
  get protocol() { return this.#p.protocol; } set protocol(v) { this.#make('protocol', String(v).replace(/:?$/, ':')); }
  get username() { return this.#p.auth.split(':')[0]; } get password() { return this.#p.auth.split(':')[1] || ''; }
  get host() { return this.#p.hostname + (this.#p.port ? ':' + this.#p.port : ''); } set host(v) { const [a, b] = String(v).split(':'); this.#make('hostname', a); if (b) this.#make('port', b); }
  get hostname() { return this.#p.hostname; } set hostname(v) { this.#make('hostname', String(v)); }
  get port() { return this.#p.port; } set port(v) { this.#make('port', String(v) === DEF[this.#p.protocol] ? '' : String(v)); }
  get origin() { return /^(https?|wss?):$/.test(this.#p.protocol) ? this.#p.protocol + '//' + this.host : 'null'; }
  get pathname() { return this.#p.pathname; } set pathname(v) { v = String(v).replace(/[?#]/g, encodeURIComponent); this.#make('pathname', this.#p.sl && v[0] !== '/' ? '/' + v : v); }
  get search() { return this.#p.search; } set search(v) { v = String(v).replace(/#/g, '%23'); this.#make('search', v && v[0] !== '?' ? '?' + v : v); }
  get hash() { return this.#p.hash; } set hash(v) { v = String(v); this.#make('hash', v && v[0] !== '#' ? '#' + v : v); }
  get searchParams() { return this.#q || (this.#q = new URLSearchParams(this.search, s => { const q = this.#q; this.#make('search', s ? '?' + s : ''); this.#q = q; })); }
  toString() { return this.#h; } toJSON() { return this.#h; }
  static canParse(u, b) { return h.url(String(u), b === undefined ? undefined : String(b)) !== null; } static parse(u, b) { return URL.canParse(u, b) ? new URL(u, b) : null; }
  static createObjectURL() { return 'about:blank'; } static revokeObjectURL() { }
}
const cur = () => { try { return new URL(G['\x01url']); } catch (e) { return new URL('about:blank'); } };
const location = {};
for (const k of ['protocol', 'host', 'hostname', 'port', 'pathname', 'search', 'hash']) own(location, k, { get: () => cur()[k], set: v => { const u = cur(); u[k] = v; h.nav(u.href, 0); }, enumerable: true });
own(location, 'href', { get: () => G['\x01url'], set: v => { h.nav(String(v), 0); }, enumerable: true });
own(location, 'origin', { get: () => cur().origin, enumerable: true });
put(location, { assign(u) { h.nav(String(u), 0); }, replace(u) { h.nav(String(u), 1); }, reload() { h.nav('', 3); }, toString() { return this.href; }, get ancestorOrigins() { return []; } });
own(G, 'location', { get: () => location, set: v => { h.nav(String(v), 0); }, enumerable: true });
const states = new Map(), stay = (s, u, r) => { if (u !== undefined && u !== null) h.hist(String(u), r); states.set(G['\x01url'], s); };      // by address
let hlen = 1;
const history = { get state() { const s = states.get(G['\x01url']); return s === undefined ? null : s; }, get length() { return hlen; }, scrollRestoration: 'auto', pushState(s, _, u) { stay(s, u, false); hlen++; }, replaceState(s, _, u) { stay(s, u, true); }, back() { h.hist(-1); }, forward() { h.hist(1); }, go(n = 0) { if (n) h.hist(+n || 0); else location.reload(); } };
glob({ URL, webkitURL: URL, URLSearchParams, history });

// ---- requests
const body = b => {
  if (b === undefined || b === null) return [null, null];
  if (b instanceof URLSearchParams) return [b.toString(), 'application/x-www-form-urlencoded;charset=UTF-8'];
  if (b instanceof FormData) { const d = '----dimensions' + Math.random().toString(36).slice(2), q = s => s.replace(/"/g, '%22').replace(/\r?\n/g, '%0D%0A'); let s = ''; for (const [k, v] of b) s += '--' + d + '\r\nContent-Disposition: form-data; name="' + q(k) + '"\r\n\r\n' + v + '\r\n'; return [s + '--' + d + '--\r\n', 'multipart/form-data; boundary=' + d]; }
  if (b instanceof Blob) return [b['\x01b'], b.type || null];
  if (b instanceof ArrayBuffer || ArrayBuffer.isView(b)) return [b, null];
  return [String(b), 'text/plain;charset=UTF-8'];
};
class Headers {
  #m = new Map();
  constructor(i) { if (!i) return; if (i instanceof Headers || i[Symbol.iterator]) for (const [k, v] of i) this.append(k, v); else for (const k of Object.keys(i)) this.append(k, i[k]); }
  #k(k) { k = String(k).toLowerCase(); if (!/^[!#$%&'*+.^_`|~0-9a-z-]+$/.test(k)) throw new TypeError('Not a header name: ' + k); return k; }
  append(k, v) { k = this.#k(k); v = String(v).trim(); this.#m.set(k, this.#m.has(k) ? this.#m.get(k) + ', ' + v : v); } set(k, v) { this.#m.set(this.#k(k), String(v).trim()); } get(k) { const v = this.#m.get(this.#k(k)); return v === undefined ? null : v; } has(k) { return this.#m.has(this.#k(k)); } delete(k) { this.#m.delete(this.#k(k)); }
  forEach(f, t) { for (const [k, v] of this) f.call(t, v, k, this); } keys() { return [...this].map(e => e[0]).values(); } values() { return [...this].map(e => e[1]).values(); } entries() { return this[Symbol.iterator](); } [Symbol.iterator]() { return [...this.#m].sort((a, b) => a[0] < b[0] ? -1 : 1).values(); }
}
const parseHeaders = t => { const r = new Headers(); for (const l of t.split('\r\n')) { const i = l.indexOf(':'); if (i > 0) try { r.append(l.slice(0, i), l.slice(i + 1)); } catch (e) { } } return r; };
class Blob {
  constructor(p = [], o = {}) { let s = new Uint8Array(p.reduce((n, x) => n + (typeof x === 'string' ? h.enc(x).byteLength : x instanceof Blob ? x.size : x.byteLength || 0), 0)), at = 0; for (const x of p) { const b = new Uint8Array(typeof x === 'string' ? h.enc(x) : x instanceof Blob ? x['\x01b'] : x.buffer ? x.buffer.slice(x.byteOffset, x.byteOffset + x.byteLength) : x); s.set(b, at); at += b.length; } hide(this, '\x01b', s.buffer); this.size = s.length; this.type = String(o.type || '').toLowerCase(); }
  text() { return Promise.resolve(h.dec(this['\x01b'])); } arrayBuffer() { return Promise.resolve(this['\x01b'].slice(0)); } slice(a, b, t) { return new Blob([this['\x01b'].slice(a, b)], { type: t }); }
}
class Body {
  #b = null; bodyUsed = false;
  constructor(b) { this.#b = b; }
  #take() { if (this.bodyUsed) return Promise.reject(new TypeError('The body was read already')); this.bodyUsed = true; const b = this.#b; return Promise.resolve(b === null ? new ArrayBuffer(0) : typeof b === 'string' ? h.enc(b) : ArrayBuffer.isView(b) ? b.buffer.slice(b.byteOffset, b.byteOffset + b.byteLength) : b); }
  get '\x01raw'() { return this.#b; } get body() { return null; }
  arrayBuffer() { return this.#take(); } text() { return this.#take().then(b => h.dec(b)); } json() { return this.text().then(JSON.parse); } bytes() { return this.#take().then(b => new Uint8Array(b)); }
  blob() { return this.#take().then(b => new Blob([b], { type: this.headers.get('content-type') || '' })); } formData() { return this.text().then(t => { const f = new FormData(); for (const [k, v] of new URLSearchParams(t)) f.append(k, v); return f; }); }
}
class Response extends Body {
  constructor(b, o = {}) { const [d, t] = body(b); super(d); this.status = o.status === undefined ? 200 : o.status; this.statusText = o.statusText || ''; this.headers = new Headers(o.headers); if (t && !this.headers.has('content-type')) this.headers.set('content-type', t); this.ok = this.status >= 200 && this.status < 300; this.url = o['\x01url'] || ''; this.type = 'basic'; this.redirected = !!o['\x01red']; }
  clone() { const r = new Response(this['\x01raw'], { status: this.status, statusText: this.statusText, headers: this.headers, '\x01url': this.url }); return r; }
  static json(v, o = {}) { return new Response(JSON.stringify(v), { ...o, headers: { 'content-type': 'application/json', ...o.headers } }); } static error() { const r = new Response(); r.type = 'error'; r.status = 0; r.ok = false; return r; }
}
class Request extends Body {
  constructor(u, o = {}) { const q = u instanceof Request ? u : null, [d, t] = body(o.body !== undefined ? o.body : q ? q['\x01raw'] : null); super(d); const r = q ? q.url : h.url(String(u), D.baseURI); if (r === null) throw new TypeError('Invalid URL'); this.url = r; this.method = String(o.method || (q ? q.method : 'GET')); if (/^(get|head|post|put|delete|options)$/i.test(this.method)) this.method = this.method.toUpperCase(); this.headers = new Headers(o.headers || (q ? q.headers : undefined)); if (t && !this.headers.has('content-type')) this.headers.set('content-type', t); this.credentials = o.credentials || (q ? q.credentials : 'same-origin'); this.signal = o.signal || (q ? q.signal : null); this.mode = o.mode || (q ? q.mode : 'cors'); if (d !== null && /^(GET|HEAD)$/.test(this.method)) throw new TypeError('A GET request has no body'); }
  clone() { return new Request(this); }
}
const fetch = (u, o) => new Promise((ok, no) => {
  const q = new Request(u, o), s = q.signal;
  if (s && s.aborted) return no(s.reason);
  const id = h.fetch(q.url, q.method, [...q.headers].map(([k, v]) => k + ': ' + v), q['\x01raw'], q.credentials === 'include' ? 2 : q.credentials === 'omit' ? 0 : 1, (st, url, hd, data, err) => { if (!st) no(new TypeError('Failed to fetch: ' + err)); else ok(new Response(data, { status: st, headers: parseHeaders(hd), '\x01url': url, '\x01red': url !== q.url.replace(/#.*/, '') })); });
  if (s) s.addEventListener('abort', () => { h.abort(id); no(s.reason); });
});
class XMLHttpRequest extends EventTarget {
  readyState = 0; status = 0; statusText = ''; responseType = ''; response = ''; responseURL = ''; timeout = 0; withCredentials = false; upload = new EventTarget(); onreadystatechange = null; onload = null; onerror = null; onloadend = null; onabort = null; ontimeout = null; onprogress = null;
  #m = 'GET'; #u = ''; #h = []; #r = new Headers(); #t = ''; #id = 0; #n = 0; #mt = null; #to = 0;
  #st(n) { this.readyState = n; this.dispatchEvent(new Event('readystatechange')); }
  #fin(t) { clearTimeout(this.#to); this.dispatchEvent(new ProgressEvent(t, { loaded: this.#n, total: this.#n, lengthComputable: true })); this.dispatchEvent(new ProgressEvent('loadend')); }
  open(m, u, a) { if (a === false) console.log('synchronous requests are sent asynchronously here'); const r = h.url(String(u), D.baseURI); if (r === null) throw new DOMException('Not an address', 'SyntaxError'); this.#m = String(m).toUpperCase(); this.#u = r; this.#h = []; this.status = 0; this.response = this.#t = ''; this.#st(1); }
  setRequestHeader(k, v) { if (this.readyState !== 1) throw new DOMException('Not opened', 'InvalidStateError'); this.#h.push([k, v]); }
  overrideMimeType(t) { this.#mt = t; }
  send(b) {
    if (this.readyState !== 1) throw new DOMException('Not opened', 'InvalidStateError');
    const [d, t] = body(b), hd = new Headers(this.#h);
    if (t && !hd.has('content-type')) hd.set('content-type', t);
    if (this.timeout > 0) this.#to = setTimeout(() => { h.abort(this.#id); this.#id = 0; this.#st(4); this.#fin('timeout'); }, this.timeout);
    this.dispatchEvent(new ProgressEvent('loadstart'));
    const done = (st, url, hs, data, err) => {
      this.#id = 0;
      if (!st) { this.#st(4); this.#fin('error'); return; }
      this.status = st; this.statusText = st === 200 ? 'OK' : ''; this.responseURL = url; this.#r = parseHeaders(hs); this.#n = data.byteLength;
      this.#st(2);
      const ty = this.responseType, cs = /charset=([\w-]+)/i.exec(this.#mt || this.#r.get('content-type') || '');
      if (ty === 'arraybuffer') this.response = data; else if (ty === 'blob') this.response = new Blob([data], { type: this.#r.get('content-type') || '' });
      else { const s = this.#t = h.dec(data, cs ? cs[1] : undefined); if (ty === 'json') { try { this.response = JSON.parse(s); } catch (e) { this.response = null; } } else if (ty === 'document') this.response = new DOMParser().parseFromString(s); else this.response = s; }
      this.#st(3); this.dispatchEvent(new ProgressEvent('progress', { loaded: this.#n, total: this.#n }));
      this.#st(4); this.#fin('load');
    };
    try { this.#id = h.fetch(this.#u, this.#m, [...hd].map(([k, v]) => k + ': ' + v), d, this.withCredentials ? 2 : 1, done); } catch (e) { setTimeout(() => done(0), 0); }
  }
  abort() { if (this.#id) { h.abort(this.#id); this.#id = 0; this.#st(4); this.#fin('abort'); } this.readyState = 0; }
  get responseText() { return this.#t; } get responseXML() { return null; }
  getResponseHeader(k) { return this.#r.get(k); } getAllResponseHeaders() { return [...this.#r].map(([k, v]) => k + ': ' + v + '\r\n').join(''); }
}
for (const [k, v] of Object.entries({ UNSENT: 0, OPENED: 1, HEADERS_RECEIVED: 2, LOADING: 3, DONE: 4 })) { hide(XMLHttpRequest, k, v); hide(P(XMLHttpRequest), k, v); }
class FormData {
  #l = [];
  constructor(f, by) { if (f) { this.#l = h.form(f); if (by && by.name) this.#l.push([by.name, by.value || '']); } }
  append(k, v) { this.#l.push([String(k), v instanceof Blob ? v : String(v)]); } set(k, v) { const i = this.#l.findIndex(e => e[0] === String(k)); if (i < 0) return this.append(k, v); this.#l = this.#l.filter((e, j) => j === i || e[0] !== String(k)); this.#l.find(e => e[0] === String(k))[1] = String(v); }
  get(k) { const e = this.#l.find(e => e[0] === String(k)); return e ? e[1] : null; } getAll(k) { return this.#l.filter(e => e[0] === String(k)).map(e => e[1]); } has(k) { return this.#l.some(e => e[0] === String(k)); } delete(k) { this.#l = this.#l.filter(e => e[0] !== String(k)); }
  forEach(f, t) { for (const [k, v] of this.#l) f.call(t, v, k, this); } keys() { return this.#l.map(e => e[0]).values(); } values() { return this.#l.map(e => e[1]).values(); } entries() { return this.#l.map(e => [...e]).values(); } [Symbol.iterator]() { return this.entries(); }
}
class TextEncoder { get encoding() { return 'utf-8'; } encode(s = '') { return new Uint8Array(h.enc(String(s))); } }
class TextDecoder { constructor(e = 'utf-8') { this.encoding = String(e).toLowerCase(); } decode(b) { return b === undefined ? '' : h.dec(b, this.encoding).replace(/^\ufeff/, ''); } }
glob({ Headers, Response, Request, fetch, XMLHttpRequest, FormData, Blob, File: class File extends Blob { constructor(p, n, o) { super(p, o); this.name = n; this.lastModified = Date.now(); } }, TextEncoder, TextDecoder });

// ---- the rest of the window
const bad64 = () => { throw new DOMException('Not base64', 'InvalidCharacterError'); }, AB = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
class Observer { constructor(f) { this.f = f; this.l = []; } observe() { } unobserve() { } disconnect() { } takeRecords() { return []; } }
const T0 = h.now();
const lang = 'en-US';
glob({
  history, navigator: { userAgent: 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) Dimensions/1.0', appName: 'Netscape', appVersion: '5.0 (Windows)', appCodeName: 'Mozilla', product: 'Gecko', vendor: '', platform: 'Win32', language: lang, languages: [lang, 'en'], onLine: true, cookieEnabled: true, doNotTrack: '1', globalPrivacyControl: true, hardwareConcurrency: 2, maxTouchPoints: 0, webdriver: false, plugins: [], mimeTypes: [], javaEnabled: () => false, sendBeacon: () => true, vibrate: () => false, permissions: { query: () => Promise.resolve({ state: 'denied', addEventListener() { } }) } },
  screen: { get width() { return G.innerWidth; }, get height() { return G.innerHeight; }, get availWidth() { return G.innerWidth; }, get availHeight() { return G.innerHeight; }, colorDepth: 24, pixelDepth: 24, orientation: { type: 'landscape-primary', angle: 0, addEventListener() { } } },
  performance: { now: () => h.now() - T0, timeOrigin: h.wall(), mark() { }, measure() { }, clearMarks() { }, clearMeasures() { }, getEntriesByType: () => [], getEntriesByName: () => [], getEntries: () => [], timing: { navigationStart: h.wall() }, navigation: { type: 0 }, addEventListener() { } },
  console: (() => { const c = {}, t = {}; for (const k of ['log', 'info', 'warn', 'error', 'debug', 'trace', 'dir', 'table', 'group', 'groupCollapsed']) c[k] = (...a) => h.log(...a.map(x => x && typeof x === 'object' && !(x instanceof Error) && !(x instanceof Node) ? (() => { try { return JSON.stringify(x) || String(x); } catch (e) { return String(x); } })() : x instanceof Node ? '<' + x.nodeName.toLowerCase() + '>' : x)); c.groupEnd = c.clear = c.timeStamp = () => { }; c.assert = (v, ...a) => { if (!v) c.error('Assertion failed', ...a); }; const n = {}; c.count = (k = 'default') => c.log(k + ': ' + (n[k] = (n[k] || 0) + 1)); c.time = k => { t[k] = h.now(); }; c.timeEnd = c.timeLog = k => c.log(k + ': ' + (h.now() - (t[k] || 0)).toFixed(1) + ' ms'); return c; })(),
  crypto: { getRandomValues: a => h.random(a), randomUUID: () => { const b = [...h.random(new Uint8Array(16))]; b[6] = b[6] & 15 | 64; b[8] = b[8] & 63 | 128; return b.map((x, i) => (i === 4 || i === 6 || i === 8 || i === 10 ? '-' : '') + x.toString(16).padStart(2, '0')).join(''); } },
  btoa: s => { s = String(s); let r = ''; for (let i = 0; i < s.length; i += 3) { const a = s.charCodeAt(i), b = s.charCodeAt(i + 1), c = s.charCodeAt(i + 2); if (a > 255 || b > 255 || c > 255) bad64(); r += AB[a >> 2] + AB[(a & 3) << 4 | b >> 4] + (b === b ? AB[(b & 15) << 2 | c >> 6] : '=') + (c === c ? AB[c & 63] : '='); } return r; },
  atob: s => { s = String(s).replace(/[\t\n\f\r ]/g, ''); if (s.length % 4 === 0) s = s.replace(/==?$/, ''); if (s.length % 4 === 1 || /[^A-Za-z0-9+/]/.test(s)) bad64(); let r = '', v = 0, n = 0; for (const c of s) { v = v << 6 | AB.indexOf(c); n += 6; if (n >= 8) { n -= 8; r += String.fromCharCode(v >> n & 255); v &= (1 << n) - 1; } } return r; },
  matchMedia: q => { const m = new EventTarget(); let last = h.media(q); own(m, 'matches', { get: () => h.media(q) }); m.media = q; m.onchange = null; m.addListener = f => m.addEventListener('change', f); m.removeListener = f => m.removeEventListener('change', f); G.addEventListener('resize', () => { const n = h.media(q); if (n !== last) { last = n; const e = new Event('change'); e.matches = n; e.media = q; m.dispatchEvent(e); } }); return m; },
  getSelection: () => ({ toString: () => h.sel(), get isCollapsed() { return !h.sel(); }, rangeCount: 0, type: 'None', anchorNode: null, focusNode: null, removeAllRanges() { }, addRange() { }, collapse() { }, selectAllChildren() { }, getRangeAt: () => new Range() }),
  open: u => { h.nav(String(u || 'about:blank'), 2); return null; }, close() { }, print() { }, stop() { }, focus() { }, blur() { }, moveTo() { }, resizeTo() { }, postMessage: d => { setTimeout(() => G.dispatchEvent(new MessageEvent('message', { data: d, origin: G.origin, source: G })), 0); },
  requestIdleCallback: f => setTimeout(() => f({ didTimeout: false, timeRemaining: () => 10 }), 1), cancelIdleCallback: i => clearTimeout(i),
  structuredClone: v => { const seen = new Map(), cl = x => { if (typeof x === 'function' || typeof x === 'symbol' || x instanceof Node) throw new DOMException('This cannot be copied', 'DataCloneError'); if (x === null || typeof x !== 'object') return x; if (seen.has(x)) return seen.get(x); let r; if (Array.isArray(x)) { r = []; seen.set(x, r); x.forEach((e, i) => { r[i] = cl(e); }); return r; } if (x instanceof Date) return new Date(+x); if (x instanceof Map) { r = new Map(); seen.set(x, r); x.forEach((e, k) => r.set(cl(k), cl(e))); return r; } if (x instanceof Set) { r = new Set(); seen.set(x, r); x.forEach(e => r.add(cl(e))); return r; } if (x instanceof RegExp) return new RegExp(x.source, x.flags); if (x instanceof ArrayBuffer) return x.slice(0); if (ArrayBuffer.isView(x)) return x.slice(); if (x instanceof Error) return Object.assign(new x.constructor(x.message)); r = {}; seen.set(x, r); for (const k of Object.keys(x)) r[k] = cl(x[k]); return r; }; return cl(v); },
  // everything counts as visible: pages that load pictures late load them at once
  IntersectionObserver: class IntersectionObserver extends Observer { observe(e) { this.l.push(e); if (this.l.length === 1) setTimeout(() => { const l = this.l; this.l = []; if (l.length) this.f(l.map(target => { const r = target.getBoundingClientRect(); return { target, isIntersecting: true, intersectionRatio: 1, boundingClientRect: r, intersectionRect: r, rootBounds: null, time: 0 }; }), this); }, 0); } unobserve(e) { this.l = this.l.filter(x => x !== e); } disconnect() { this.l = []; } },
  ResizeObserver: class ResizeObserver extends Observer { observe(e) { setTimeout(() => { const r = e.getBoundingClientRect(); this.f([{ target: e, contentRect: r, borderBoxSize: [{ inlineSize: r.width, blockSize: r.height }], contentBoxSize: [{ inlineSize: r.width, blockSize: r.height }] }], this); }, 0); } },
  MutationObserver: class MutationObserver extends Observer { }, PerformanceObserver: class PerformanceObserver extends Observer { },
});
G.onerror = G.onload = G.onresize = G.onscroll = G.onunload = G.onbeforeunload = G.onhashchange = G.onpopstate = G.onmessage = null;
})();
