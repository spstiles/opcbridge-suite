const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const source = fs.readFileSync(require('node:path').join(__dirname, '../public/js/hmi.js'), 'utf8');
const element = () => ({ children: [], handlers: {}, classList: { add() {}, remove() {}, contains() { return false; } }, setAttribute() {}, focus() {}, append(...items) { this.children.push(...items); }, appendChild(item) { this.children.push(item); }, addEventListener(name, fn) { this.handlers[name] = fn; } });
function picker(files, allowed = true) {
  const nodes = Object.fromEntries(['imageToolOverlay', 'imageToolList', 'imageToolCloseBtn'].map(id => [id, element()]));
  const ctx = vm.createContext({ document: { getElementById: id => nodes[id], createElement: element }, window: { addEventListener() {} }, leftImageToolBtn: element(), isEditMode: true, canEdit: () => allowed, currentScreenObj: {}, poseEditSession: null, activeLayerEditable: () => true, currentTool: 'select', selectedIndices: [], setTool(tool) { ctx.currentTool = tool; }, imgUrl: file => '/img/' + file, fetch: async () => ({ ok: true, json: async () => ({ files }) }) });
  const start = source.indexOf('const imageToolOverlay =');
  vm.runInContext(source.slice(start, source.indexOf('if (leftTextToolBtn) {\n  leftTextToolBtn.addEventListener', start)), ctx);
  return { ctx, nodes };
}
test('image picker chooses the existing asset for the pending rectangle or replacement', async () => {
  const { ctx, nodes } = picker(['z.png', 'a.svg']);
  await vm.runInContext('openImageTool(file => { chosenFile = file; })', ctx);
  const buttons = nodes.imageToolList.children;
  assert.equal(buttons.length, 2);
  assert.equal(buttons[0].children[1].textContent, 'a.svg');
  buttons[0].handlers.click();
  assert.equal(ctx.chosenFile, 'a.svg');
  assert.equal(ctx.currentTool, 'select');
});
test('image picker respects editing permissions and explains an empty asset list', async () => {
  const denied = picker(['a.png'], false);
  await vm.runInContext('openImageTool()', denied.ctx);
  assert.equal(denied.nodes.imageToolList.children.length, 0);
  const empty = picker([]);
  await vm.runInContext('openImageTool()', empty.ctx);
  assert.match(empty.nodes.imageToolList.textContent, /File Manager/);
});
test('drawn image bounds are retained with undo, selection and dirty state', () => {
  const objects = []; const calls = [];
  const ctx = vm.createContext({ isEditMode: true, canEdit: () => true, currentScreenObj: {}, activeLayerEditable: () => true, ensureActiveObjects: () => objects, snapValue: value => value, MIN_RESIZE_SIZE: 5, recordHistory: () => calls.push('history'), renderScreen() {}, syncEditorFromScreen() {}, setDirty: flag => calls.push(flag), setEditorTab: tab => calls.push(tab) });
  const start = source.indexOf('const insertImageInBounds =');
  vm.runInContext(source.slice(start, source.indexOf('const openImageTool =', start)), ctx);
  vm.runInContext('insertImageInBounds("pump.png", {x: 40, y: 50, w: 240, h: 80})', ctx);
  assert.equal(JSON.stringify(objects[0]), JSON.stringify({ type: 'image', src: 'pump.png', x: 40, y: 50, w: 240, h: 80 }));
  assert.deepEqual(calls, ['history', true, 'properties']);
  assert.equal(vm.runInContext('selectedIndices[0]', ctx), 0);
});
test('replacement changes the selected image while preserving geometry and rejects a stale selection', () => {
  const obj = { type: 'image', src: 'old.png', x: 12, w: 200 };
  let histories = 0;
  const ctx = vm.createContext({ isEditMode: true, canEdit: () => true, selectedIndices: [0], getActiveObjects: () => [obj], objectOnEditableLayer: () => true, recordHistory: () => histories++, renderScreen() {}, syncEditorFromScreen() {}, setDirty() {} });
  const start = source.indexOf('const updateImageProperty =');
  vm.runInContext(source.slice(start, source.indexOf('function refreshImageProperties', start)), ctx);
  ctx.expected = obj;
  vm.runInContext('updateImageProperty({src: "new.svg"}, expected)', ctx);
  assert.equal(obj.src, 'new.svg'); assert.equal(obj.w, 200); assert.equal(obj.x, 12);
  vm.runInContext('updateImageProperty({src: "wrong.png"}, {})', ctx);
  assert.equal(obj.src, 'new.svg'); assert.equal(histories, 1);
});
test('image selection suppresses screen settings and has dedicated editable properties', () => {
  const html = fs.readFileSync(require('node:path').join(__dirname, '../public/index.html'), 'utf8');
  assert.match(source, /screenProps.classList.toggle\("is-hidden", isMulti \|\| Boolean\(obj\)\)/);
  for (const id of ['imageProps', 'imageSource', 'imageChangeBtn', 'image-x', 'image-y', 'image-w', 'image-h', 'image-rotation', 'imageFit']) assert.equal(html.split(`id="${id}"`).length - 1, 1);
});
test('canceling the image picker does not insert or replace an image', async () => {
  const { ctx, nodes } = picker(['a.png']);
  await vm.runInContext('openImageTool(() => { changed = true; })', ctx);
  vm.runInContext('closeImageTool()', ctx);
  nodes.imageToolList.children[0].handlers.click();
  assert.equal(ctx.changed, undefined);
});
