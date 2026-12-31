/* Page activity (injected by prajna-engine, in its own script world: the page
 * can neither see nor fake it). Reports, as short strings:
 *   draft / nodraft   the text field last typed in holds unsent text
 *   sent              that text was just sent (Enter or a click emptied it)
 *   activity          text is still arriving after that (at most 2 a second)
 * The engine decides from these when an answer is ready and when stopping it
 * would lose something. Costs nothing until the user types: the mutation
 * observer runs only between `sent` and done(). */
(() => {
  if (window.__prajnaActivity)
    return;
  const post = (m) => {
    try {
      window.webkit.messageHandlers.prajna.postMessage(m);
    } catch (e) { /* no handler: nothing to report to */ }
  };
  let editor = null, draft = false, obs = null, last = 0;

  const isField = (e) => e.tagName === 'TEXTAREA' ||
    (e.tagName === 'INPUT' && /^(text|search)$/.test(e.type));
  /* the editing host, or the field itself; never a password */
  function editorOf(ev) {
    let e = ev.composedPath()[0];
    if (e && e.nodeType !== 1)
      e = e.parentElement;
    if (!e || isField(e))
      return e;
    if (!e.isContentEditable)
      return null;
    while (e.parentElement && e.parentElement.isContentEditable)
      e = e.parentElement;
    return e;
  }
  const hasText = () => !!editor && editor.isConnected &&
    !!(isField(editor) ? editor.value : editor.textContent || '').trim();

  function update() {
    const now = hasText();
    if (now === draft)
      return false;
    draft = now;
    post(now ? 'draft' : 'nodraft');
    return !now;
  }

  function watch() {
    post('sent');
    last = performance.now();
    if (obs)
      return;
    obs = new MutationObserver((list) => {
      const t = performance.now();
      if (t - last < 500)
        return;
      for (const m of list) {
        if (editor && editor.contains(m.target))
          continue;
        if (m.type === 'characterData' || [...m.addedNodes].some(n => n.textContent)) {
          last = t;
          post('activity');
          return;
        }
      }
    });
    obs.observe(document, {childList: true, subtree: true, characterData: true});
  }

  /* did what the user just did send the text? The page empties the field a
   * moment later, without an input event of its own. */
  function maybeSent() {
    if (!draft)
      return;
    let seen = false;
    for (const ms of [50, 300, 1200])
      setTimeout(() => {
        if (!seen && update()) {
          seen = true;
          watch();
        }
      }, ms);
  }

  addEventListener('input', (ev) => {
    if (!ev.isTrusted)
      return;
    const e = editorOf(ev);
    if (e) {
      editor = e;
      update();
    }
  }, true);
  addEventListener('keydown', (ev) => {
    if (ev.isTrusted && ev.key === 'Enter' && !ev.shiftKey && !ev.isComposing)
      maybeSent();
  }, true);
  addEventListener('click', (ev) => {
    if (ev.isTrusted)
      maybeSent();
  }, true);

  const STOP = /\b(stop|interrompi|ferma|arr[eê]ter|interrompre|stoppen|abbrechen|detener|parar|停止)\b|停止|중지/i;
  window.__prajnaActivity = {
    /* a "stop generating" button is on screen: silence isn't the end */
    generating() {
      for (const b of document.querySelectorAll('button')) {
        const label = (b.getAttribute('aria-label') || '') + ' ' + (b.getAttribute('data-testid') || '').replace(/[-_]/g, ' ');
        if (STOP.test(label) && b.getClientRects().length)
          return true;
      }
      return false;
    },
    done() {
      if (obs)
        obs.disconnect();
      obs = null;
    },
  };
})();
