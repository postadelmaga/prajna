/* Body of an async function run by prajna-engine when files are dropped on
 * the page (WPE has no drag-and-drop API). Arguments: x, y in CSS pixels and
 * `files`, lines of "base64(name) mime base64(data)". Replays a drop with
 * real File objects; a page that ignores it gets them through its file
 * field, like an upload. Returns whether the page took them. */
const bytes = (b64) => {
  const s = atob(b64), a = new Uint8Array(s.length);
  for (let i = 0; i < s.length; i++)
    a[i] = s.charCodeAt(i);
  return a;
};
const dt = new DataTransfer();
for (const line of files.split('\n')) {
  if (!line)
    continue;
  const [name, type, data] = line.split(' ');
  dt.items.add(new File([bytes(data)], new TextDecoder().decode(bytes(name)), {type}));
}
const target = () => document.elementFromPoint(x, y) || document.body;
const fire = (type, el) => {
  const ev = new DragEvent(type, {bubbles: true, cancelable: true, composed: true, clientX: x, clientY: y, dataTransfer: dt});
  el.dispatchEvent(ev);
  return ev.defaultPrevented;
};
fire('dragenter', target());
fire('dragover', target());
/* many pages put up a drop zone on dragenter: let it appear */
await new Promise(r => setTimeout(r, 120));
const el = target();
fire('dragenter', el);
fire('dragover', el);
if (fire('drop', el))
  return true;
fire('dragleave', el);
const input = [...document.querySelectorAll('input[type=file]')].find(i => !i.disabled);
if (!input)
  return false;
input.files = dt.files;
input.dispatchEvent(new Event('input', {bubbles: true}));
input.dispatchEvent(new Event('change', {bubbles: true}));
return true;
