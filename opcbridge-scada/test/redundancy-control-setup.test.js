const { test } = require('node:test');
const assert = require('node:assert/strict');
const vm = require('node:vm');
const fs = require('node:fs');
const context = vm.createContext({});
vm.runInContext(fs.readFileSync(require('node:path').join(__dirname, '../public/redundancy-control-setup.js'), 'utf8'), context);
const { createDraft, selection, move } = context.RedundantControlSetup;
const plain = value => JSON.parse(JSON.stringify(value));
function source({ scripts = [], blocks = [], drafts = [], deployed = [], extra = {} } = {}) {
 const configuration = { automation: { version: 1, scripts, blocks, ...extra }, drafts, deployed };
 return { revision: 'revision', configuration, items: Object.fromEntries(['scripts','blocks','drafts','deployed'].map(kind => [kind, (kind === 'scripts' || kind === 'blocks' ? configuration.automation[kind] : configuration[kind]).map(item => ({ ...item, content_revision: item.content || item.name }))])) };
}
const catalog = (one, two) => ({ catalogs: { peer1: source(one), peer2: source(two) } });
test('draft-only Flow never becomes deployed; conflicting versions are chosen independently', () => {
 const draft = createDraft(catalog({ drafts: [{id:'a',name:'Pump',content:'one'}] }, { drafts: [{id:'b',name:'Pump',content:'two'}], deployed:[{id:'b',name:'Pump',content:'live'}] }));
 assert.throws(() => selection(draft), /Choose the saved draft/);
 draft.items[0].draft = 'peer1';
 assert.deepEqual(plain(selection(draft).flows[0]), {target_id:'a',draft:{peer:'peer1',id:'a'},deployed:{peer:'peer2',id:'b'}});
 const onlyDraft = selection(createDraft(catalog({ drafts:[{id:'a',name:'Draft'}] }, {})));
 assert.equal(onlyDraft.flows[0].deployed, null);
});
test('Automation preserves execution order and supports one-position changes', () => {
 const draft = createDraft(catalog({scripts:[{id:'z',name:'Zulu'},{id:'a',name:'Alpha'}]}, {scripts:[{id:'b',name:'Beta'}]}));
 assert.deepEqual(plain(selection(draft).scripts.map(item => item.source.id)), ['z','a','b']);
 move(draft, draft.items[1].key, -1);
 assert.deepEqual(plain(selection(draft).scripts.map(item => item.source.id)), ['a','z','b']);
 draft.items.find(item => item.name === 'Zulu').included = false;
 assert.deepEqual(plain(selection(draft).scripts.map(item => item.source.id)), ['a','b']);
});
test('duplicate names within a source remain separate; IDs are unique across Automation kinds', () => {
 const draft = createDraft(catalog({scripts:[{id:'same',name:'Repeat'},{id:'other',name:'Repeat'}],blocks:[{id:'same',name:'Block'}]}, {scripts:[{id:'same',name:'Repeat'}]}));
 assert.equal(draft.items.length,4);
 const selected = selection(draft);
 const ids = [...selected.scripts,...selected.blocks].map(item => item.target_id);
 assert.equal(new Set(ids).size,4);
});
test('unknown Automation settings require an explicit source when different', () => {
 const draft = createDraft(catalog({scripts:[{id:'s',name:'Code'}],extra:{custom:'one'}}, {extra:{custom:'two'}}));
 assert.throws(() => selection(draft), /Automation settings/);
 draft.settingsPeer = 'peer2';
 assert.equal(selection(draft).automation_settings_peer, 'peer2');
 assert.equal(draft.catalog.catalogs.peer2.configuration.automation.custom, 'two');
});
test('identical definitions collapse once; excluded conflicts and empty results are valid', () => {
 const draft = createDraft(catalog({scripts:[{id:'one',name:'Same'}]}, {scripts:[{id:'two',name:'Same'}]}));
 assert.equal(selection(draft).scripts.length,1);
 draft.items[0].included = false;
 assert.equal(selection(draft).scripts.length,0);
});
test('connection mappings follow the selected target version and node', () => {
 const draft = createDraft(catalog({drafts:[{id:'flow-a',name:'Pump'}]}, {}));
 draft.connectionMappings.push({section:'drafts',item_id:draft.items[0].targetId,node_id:'input',connection_id:'merged-plc'});
 const result = selection(draft);
 assert.deepEqual(plain(result.flow_connection_mappings), [{section:'drafts',item_id:'flow-a',node_id:'input',connection_id:'merged-plc'}]);
 assert.equal(result.flows[0].deployed,null);
});
test('code review acknowledgement retains the exact selected source revision', () => {
 const draft = createDraft(catalog({scripts:[{id:'script-a',name:'Pump'}]}, {}));
 draft.codeReviews.push({section:'scripts',item_id:'script-a',location:'source',source_revision:'code-hash',workspace_revision:'workspace-hash'});
 assert.deepEqual(plain(selection(draft).code_reference_reviews), [{section:'scripts',item_id:'script-a',location:'source',source_revision:'code-hash',workspace_revision:'workspace-hash'}]);
});

test('empty results remain valid without selecting conflicting Automation metadata',()=>{
 const draft=createDraft(catalog({extra:{custom:'one'}},{extra:{custom:'two'}}));
 assert.equal(selection(draft).scripts.length,0);
 assert.equal(selection(draft).automation_settings_peer,'peer1');
});
