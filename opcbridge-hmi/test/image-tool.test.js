const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const source = fs.readFileSync(require('node:path').join(__dirname, '../public/js/hmi.js'), 'utf8');
const element = () => ({ children: [], handlers: {}, classList: { add() {}, remove() {}, contains() { return false; } }, setAttribute() {}, focus() {}, append(...items) { this.children.push(...items); }, appendChild(item) { this.children.push(item); }, addEventListener(name, fn) { this.handlers[name] = fn; } });
function picker(files, allowed = true) {
  const nodes = Object.fromEntries(['imageToolOverlay', 'imageToolList', 'imageToolCloseBtn'].map(id => [id, element()]));
  const ctx = vm.createContext({ document: { getElementById: id => nodes[id], createElement: element }, window: { addEventListener() {} }, leftImageToolBtn: element(), isEditMode: true, canEdit: () => allowed, currentScreenObj: {}, poseEditSession: null, activeLayerEditable: () => true, currentTool: 'select', pendingImageFile: '', setTool(tool) { ctx.currentTool = tool; }, imgUrl: file => '/img/' + file, fetch: async () => ({ ok: true, json: async () => ({ files }) }) });
  const start = source.indexOf('const imageToolOverlay =');
  vm.runInContext(source.slice(start, source.indexOf('if (leftTextToolBtn) {\n  leftTextToolBtn.addEventListener', start)), ctx);
  return { ctx, nodes };
}
test('image picker selects existing assets without uploading or inserting immediately', async () => {
  const { ctx, nodes } = picker(['z.png', 'a.svg']);
  await vm.runInContext('openImageTool()', ctx);
  const buttons = nodes.imageToolList.children;
  assert.equal(buttons.length, 2);
  assert.equal(buttons[0].children[1].textContent, 'a.svg');
  buttons[0].handlers.click();
  assert.equal(ctx.pendingImageFile, 'a.svg');
  assert.equal(ctx.currentTool, 'image');
});
test('image picker respects editing permissions and explains an empty asset list', async () => {
  const denied = picker(['a.png'], false);
  await vm.runInContext('openImageTool()', denied.ctx);
  assert.equal(denied.nodes.imageToolList.children.length, 0);
  const empty = picker([]);
  await vm.runInContext('openImageTool()', empty.ctx);
  assert.match(empty.nodes.imageToolList.textContent, /File Manager/);
});
test('image placement uses existing object insertion, history, selection and dirty state', () => {
  const objects = []; const calls = [];
  const ctx = vm.createContext({ isEditMode: true, currentScreenObj: {}, ensureActiveObjects: () => objects, toActivePoint: p => ({ x: p.x - 10, y: p.y - 20 }), createLibraryDropObject: (kind, x, y) => ({ type: 'image', src: kind.slice(6), x, y }), recordHistory: () => calls.push('history'), renderScreen() {}, syncEditorFromScreen() {}, setDirty: flag => calls.push(flag), setEditorTab: tab => calls.push(tab) });
  const start = source.indexOf('const insertLibraryItemAt =');
  vm.runInContext(source.slice(start, source.indexOf('function updateSelectionOverlays()', start)), ctx);
  vm.runInContext('insertLibraryItemAt("image:pump.png", {x: 50, y: 70})', ctx);
  assert.deepEqual(objects[0], { type: 'image', src: 'pump.png', x: 40, y: 50 });
  assert.deepEqual(calls, ['history', true, 'properties']);
  assert.equal(vm.runInContext('selectedIndices[0]', ctx), 0);
});
