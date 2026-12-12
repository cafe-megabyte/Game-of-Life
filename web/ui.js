// Small UI building blocks: toasts, dialogs, the command palette and the
// context menu (plan 10). Every visible string comes from i18n.js.
import {t} from './i18n.js';

function element(tag, className, attributes = {}) {
  const el = document.createElement(tag);
  if (className) el.className = className;
  for (const [key, value] of Object.entries(attributes)) el.setAttribute(key, value);
  return el;
}

// ---- Toasts ---------------------------------------------------------------------------

export function createToasts(host) {
  const box = element('div', 'toasts', {role: 'status', 'aria-live': 'polite'});
  host.append(box);
  // duration Infinity keeps the toast until close(); update() changes its text.
  return function toast(text, {error = false, duration = 2600} = {}) {
    const item = element('div', error ? 'toast error' : 'toast');
    item.textContent = text;
    box.append(item);
    while (box.children.length > 3) box.firstChild.remove();
    if (Number.isFinite(duration)) setTimeout(() => item.remove(), error ? Math.max(duration, 5000) : duration);
    return {update(next) { item.textContent = next; }, close() { item.remove(); }};
  };
}

// ---- Modal layers --------------------------------------------------------------------------

// A backdrop that closes on Escape or a click outside its content.
// It covers the visual viewport, not the layout viewport: when the on-screen
// keyboard opens (iOS keeps the layout viewport and overlays the keyboard),
// the backdrop shrinks to the visible part so a bottom sheet sits above it.
function layer(host, content, onClose) {
  const backdrop = element('div', 'backdrop');
  backdrop.append(content);
  const vv = window.visualViewport;
  const fit = () => {
    const top = host.getBoundingClientRect().top;
    backdrop.style.top = `${Math.max(0, vv.offsetTop - top)}px`;
    backdrop.style.height = `${vv.height}px`;
    backdrop.style.bottom = 'auto';
    // iOS keeps innerHeight when the keyboard opens; a much smaller visual
    // viewport means the keyboard is up.
    backdrop.classList.toggle('keyboard', vv.height < window.innerHeight * 0.85);
  };
  if (vv) { vv.addEventListener('resize', fit); vv.addEventListener('scroll', fit); }
  const close = () => {
    backdrop.remove();
    document.removeEventListener('keydown', key, true);
    if (vv) { vv.removeEventListener('resize', fit); vv.removeEventListener('scroll', fit); }
    onClose?.();
  };
  const key = event => { if (event.key === 'Escape') { event.preventDefault(); event.stopPropagation(); close(); } };
  backdrop.addEventListener('pointerdown', event => { if (event.target === backdrop) close(); });
  document.addEventListener('keydown', key, true);
  host.append(backdrop);
  if (vv) fit();
  return close;
}

// fields: [{name, labelKey, type: 'text' | 'number' | 'select', value, options: [{value, label}]}]
// validate(values) returns an error text or null (may be async). Resolves
// with the values, or null when cancelled.
export function openDialog(host, {titleKey, fields = [], body = null, okKey = 'dialog.ok', cancel = true, validate}) {
  return new Promise(resolve => {
    const form = element('form', 'dialog', {role: 'dialog', 'aria-modal': 'true'});
    const title = element('h2');
    title.textContent = t(titleKey);
    // The content scrolls on its own; title and buttons stay visible even
    // when the on-screen keyboard leaves little room.
    const content = element('div', 'content');
    form.append(title, content);
    if (body) content.append(body);
    const inputs = {};
    for (const field of fields) {
      const id = `field-${field.name}-${Math.random().toString(36).slice(2)}`;
      const label = element('label', '', {for: id});
      label.textContent = t(field.labelKey);
      let input;
      if (field.type === 'select') {
        input = element('select', '', {id});
        for (const option of field.options) {
          const o = element('option', '', {value: option.value});
          o.textContent = option.label;
          input.append(o);
        }
      } else {
        input = element('input', '', {id, type: field.type === 'number' ? 'text' : 'text', autocomplete: 'off', spellcheck: 'false'});
        if (field.type === 'number') input.inputMode = 'numeric';
      }
      input.value = field.value ?? '';
      inputs[field.name] = input;
      content.append(label, input);
    }
    const error = element('div', 'error', {role: 'alert'});
    const buttons = element('div', 'buttons');
    const ok = element('button', 'primary', {type: 'submit'});
    ok.textContent = t(okKey);
    if (cancel) {
      const no = element('button', '', {type: 'button'});
      no.textContent = t('dialog.cancel');
      no.addEventListener('click', () => close());
      buttons.append(no);
    }
    buttons.append(ok);
    content.append(error);
    form.append(buttons);
    let result = null;
    const close = layer(host, form, () => resolve(result));
    form.addEventListener('submit', async event => {
      event.preventDefault();
      const values = Object.fromEntries(Object.entries(inputs).map(([k, el]) => [k, el.value]));
      const problem = validate ? await validate(values) : null;
      if (problem) { error.textContent = problem; return; }
      result = values;
      close();
    });
    content.addEventListener('focusin', event => setTimeout(() => event.target.scrollIntoView?.({block: 'nearest'}), 300));
    (Object.values(inputs)[0] ?? ok).focus();
    Object.values(inputs)[0]?.select?.();
  });
}

// ---- Command palette ---------------------------------------------------------------------------

// commands: [{id, label, shortcut, enabled(), run()}]
export function openPalette(host, commands, onClose) {
  const box = element('div', 'palette', {role: 'dialog', 'aria-modal': 'true'});
  const input = element('input', '', {type: 'search', autocomplete: 'off', spellcheck: 'false', role: 'combobox', 'aria-expanded': 'true'});
  input.placeholder = t('palette.placeholder');
  const list = element('ul', '', {role: 'listbox'});
  box.append(input, list);
  let shown = [], index = 0;
  const close = layer(host, box, onClose);
  const fold = text => text.toLocaleLowerCase().normalize('NFD').replace(/\p{M}/gu, '');
  function render() {
    const words = fold(input.value).split(/\s+/).filter(Boolean);
    shown = commands.filter(c => words.every(w => fold(c.label).includes(w) || c.id.toLowerCase().includes(w)));
    index = Math.min(index, Math.max(0, shown.length - 1));
    list.replaceChildren();
    if (!shown.length) {
      const empty = element('li', 'empty');
      empty.textContent = t('palette.empty');
      list.append(empty);
      return;
    }
    shown.forEach((c, i) => {
      const li = element('li', '', {role: 'option', 'aria-selected': String(i === index), 'aria-disabled': String(!c.enabled())});
      labelRow(li, {label: c.label, shortcut: c.shortcut, checked: c.checked?.()}, true);
      li.addEventListener('pointerdown', event => { event.preventDefault(); index = i; choose(); });
      list.append(li);
    });
    list.children[index]?.scrollIntoView({block: 'nearest'});
  }
  function choose() {
    const c = shown[index];
    if (!c || !c.enabled()) return;
    close();
    c.run();
  }
  input.addEventListener('input', () => { index = 0; render(); });
  input.addEventListener('keydown', event => {
    if (event.key === 'ArrowDown') { index = Math.min(shown.length - 1, index + 1); render(); event.preventDefault(); }
    else if (event.key === 'ArrowUp') { index = Math.max(0, index - 1); render(); event.preventDefault(); }
    else if (event.key === 'Enter') { event.preventDefault(); choose(); }
  });
  render();
  input.focus();
  return close;
}

// ---- Context menu -------------------------------------------------------------------------------

// A label row with an optional check mark (for commands that switch
// something on or off, or pick one of several options).
function labelRow(li, item, checkColumn) {
  if (checkColumn) {
    const check = element('span', 'check', {'aria-hidden': 'true'});
    check.textContent = item.checked ? '✓' : '';
    li.append(check);
  }
  if (item.checked !== undefined) {
    li.setAttribute('role', li.getAttribute('role') === 'option' ? 'option' : 'menuitemcheckbox');
    li.setAttribute('aria-checked', String(!!item.checked));
  }
  const name = element('span', 'name');
  name.textContent = item.label;
  li.append(name);
  if (item.shortcut) { const k = element('kbd'); k.textContent = item.shortcut; li.append(k); }
}

// items: [{label, shortcut, enabled, checked, run} | {heading} | 'sep']
// checked: undefined for plain commands, true/false for switchable ones.
export function openMenu(host, x, y, items) {
  const menu = element('ul', 'menu', {role: 'menu'});
  const close = () => {
    menu.remove();
    document.removeEventListener('pointerdown', outside, true);
    document.removeEventListener('keydown', key, true);
  };
  const outside = event => { if (!menu.contains(event.target)) close(); };
  const key = event => { if (event.key === 'Escape') { event.stopPropagation(); close(); } };
  const checkColumn = items.some(item => item && item.checked !== undefined);
  for (const item of items) {
    if (item === 'sep') { menu.append(element('li', 'sep', {role: 'separator'})); continue; }
    const li = element('li', item.heading ? 'heading' : '', {role: item.heading ? 'presentation' : 'menuitem'});
    if (item.heading) { li.textContent = item.heading; menu.append(li); continue; }
    labelRow(li, item, checkColumn);
    const enabled = item.enabled !== false;
    li.setAttribute('aria-disabled', String(!enabled));
    if (enabled) li.addEventListener('click', () => { close(); item.run(); });
    menu.append(li);
  }
  host.append(menu);
  const r = menu.getBoundingClientRect(), H = host.getBoundingClientRect();
  menu.style.left = `${Math.max(4, Math.min(x, H.width - r.width - 4))}px`;
  menu.style.top = `${Math.max(4, Math.min(y, H.height - r.height - 4))}px`;
  setTimeout(() => {
    document.addEventListener('pointerdown', outside, true);
    document.addEventListener('keydown', key, true);
  });
  return close;
}
