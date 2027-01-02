const { test } = require('node:test');
const assert = require('node:assert/strict');
const vm = require('node:vm');
const fs = require('node:fs');
const code = fs.readFileSync(require('node:path').join(__dirname,'../public/app.js'),'utf8');
const plain = value => JSON.parse(JSON.stringify(value));
function helpers(overrides = {}) {
 const calls=[];
 const context=vm.createContext({state:{sharedView:true,flowControlRevisions:{peer1:'opened',peer2:'opened'},logicControlRevisions:{peer1:'logic-opened',peer2:'logic-opened'}},
  apiGet:async()=>({catalogs:{peer1:{revision:'current',configuration:{}},peer2:{revision:'current',configuration:{}}}}),
  apiPostJson:async(route,body)=>{calls.push({route,body});return {ok:true,plan:{phase:'completed',candidate_revision:'accepted'}};},
  flowSetStatus:()=>{},setLogicStatus:()=>{},
  window:{setInterval:()=>1,clearInterval:()=>{}},...overrides});
 const start=code.indexOf('async function loadSharedControlCatalog(');
 vm.runInContext(code.slice(start,code.indexOf('async function refreshFlowTab(',start)),context);
 return {context,calls};
}
test('coordinated save uses the editor snapshot, copies its definition and updates only that editor', async()=>{
 const {context,calls}=helpers();const definition={id:'pump',name:'Changed'};
 await context.saveFlowChange('save',definition);
 assert.equal(calls[0].body.action,'run');assert.equal(calls[0].body.command,'edit');
 assert.deepEqual(plain(calls[0].body.change.expected_revisions),{peer1:'opened',peer2:'opened'});
 definition.name='Later';assert.equal(calls[0].body.change.definition.name,'Changed');
 assert.equal(context.state.flowControlRevisions.peer1,'accepted');
 assert.equal(context.state.logicControlRevisions.peer1,'logic-opened');
});
test('failed saves retain the old revision and release the busy guard',async()=>{
 const {context}=helpers({apiPostJson:async()=>{throw Error('Active server changed');}});
 await assert.rejects(context.saveFlowChange('delete','pump'),/Active server changed/);
 assert.equal(context.state.flowControlRevisions.peer1,'opened');assert.equal(context.state.controlEditInProgress,false);
 context.state.controlEditInProgress=true;
 await assert.rejects(context.saveFlowChange('delete','pump'),/already running/);
});
test('standalone Flow writes keep their existing API routes',async()=>{
 const {context,calls}=helpers();context.state.sharedView=false;
 await context.saveFlowChange('save',{id:'pump'});await context.saveFlowChange('delete','pump');
 assert.deepEqual(calls.map(value=>value.route),['/api/flow/flows','/api/flow/flows/pump/delete']);
});
test('loading rejects mismatched peers and pending operations',async()=>{
 const {context}=helpers({apiGet:async()=>({catalogs:{peer1:{revision:'one'},peer2:{revision:'two'}}})});
 await assert.rejects(context.loadSharedControlCatalog(),/Merge Flows/);
 context.apiGet=async()=>({plan:{phase:'committed'},catalogs:{}});
 await assert.rejects(context.loadSharedControlCatalog(),/Finish the pending/);
});
test('background Flow refresh cannot advance a dirty editor snapshot',async()=>{
 const {context,calls}=helpers({els:{},loadConnectionsList:async()=>{},loadWorkspaceConnectionObjects:async()=>{},flowCurrentDraft:()=>({id:'pump'}),
  flowSortedDrafts:()=>[],refreshFlowRuntimeDisplay:()=>{},flowSetStatus:()=>{},isPanelActive:()=>false,
  apiGet:async route=>{calls.push(route);return {drafts:[{id:'other'}],deployed:[],runtime:{}};}});
 context.state.flowDrafts=[{id:'pump',name:'Unsaved'}];context.state.flowSelectedId='pump';
 const start=code.indexOf('async function refreshFlowTab(');vm.runInContext(code.slice(start,code.indexOf('async function saveFlow()',start)),context);
 await context.refreshFlowTab({preserveDraft:true});
 assert.equal(context.state.flowDrafts[0].name,'Unsaved');assert.equal(context.state.flowControlRevisions.peer1,'opened');
 assert.deepEqual(calls,['/api/flow/flows']);
});
test('Automation editing preserves unrecognized settings and per-item metadata',()=>{
 const context=vm.createContext({});const start=code.indexOf('function normalizeLogicScript(');
 vm.runInContext(code.slice(start,code.indexOf('function currentLogicScript()',start)),context);
 const result=context.normalizeLogicConfig({custom_setting:'keep',scripts:[{id:'s',source:'let n=1;',custom:'keep'}],blocks:[]});
 assert.equal(result.custom_setting,'keep');assert.equal(result.scripts[0].custom,'keep');
});
test('Flow API cannot use the legacy single-server save path for a redundant pair',async()=>{
 const source=fs.readFileSync(require('node:path').join(__dirname,'../server.js'),'utf8');
 const start=source.indexOf("  if (url.pathname === '/api/flow/status'");const end=source.indexOf("  if (url.pathname === '/api/scada/auth-admin')",start);
 let posts=0;const replies=[];
 const context=vm.createContext({Buffer,req:{method:'POST'},url:new URL('http://test/api/flow/flows'),res:{},sharedEditAccess:{enabled:true,allowed:true,shared_address:'shared',control_features:{flow:true}},
  requireManageServerPerm:async()=>true,readBody:async()=>Buffer.from('{}'),sendJson:(_res,status,body)=>replies.push({status,body}),
  controlFeatureRedundant:require('../redundancy-edit-access').controlFeatureRedundant,isSharedAccess:require('../redundancy-edit-access').isSharedAccess,localFeatureError:()=>({error:'Local feature'}),
  flowApiRequest:async()=>{posts++;return {ok:true,status:200,json:{ok:true}};},editError:()=>({error:'Shared IP required'})});
 const run=()=>vm.runInContext(`(async()=>{${source.slice(start,end)}})()`,context);
 await run();assert.equal(replies.pop().status,409);assert.equal(posts,0);
 context.sharedEditAccess.allowed=false;await run();assert.equal(replies.pop().status,403);assert.equal(posts,0);
 context.sharedEditAccess.enabled=false;await run();assert.equal(replies.pop().status,200);assert.equal(posts,1);
 context.sharedEditAccess={enabled:true,allowed:true,shared_address:'shared',control_features:{flow:true}};context.req.method='GET';await run();assert.equal(replies.pop().status,200);
 context.req.method='POST';context.url=new URL('http://test/api/flow/flows/pump/inject/input');await run();assert.equal(replies.pop().status,200);
});
