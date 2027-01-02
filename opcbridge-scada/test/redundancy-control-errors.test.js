const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const source = fs.readFileSync(`${__dirname}/../public/app.js`,'utf8');
function editor(save) {
 const draft={id:'f',name:'Before',enabled:true,mode:'monitor'};const messages=[];
 const context=vm.createContext({state:{flowEditVersion:0},document:{getElementById:()=>null},els:{flowName:{value:'Flow'},flowEnabled:{checked:true}},
 flowCurrentDraft:()=>draft,renderFlowEditor:()=>{},refreshFlowTab:async()=>{},flowSetStatus:(message)=>messages.push(message),saveFlowChange:save});
 const start=source.indexOf('async function saveFlow()');
 vm.runInContext(source.slice(start,source.indexOf('function deleteSelectedFlowNode()',start)),context);
 return {context,draft,messages};
}
test('Save applies enabled outputs once and keeps validation failures inline',async()=>{
 let calls=0;const {context,messages}=editor(async(action,flow)=>{
  calls++;assert.equal(action,'save');assert.equal(flow.mode,'active');assert.equal(flow.enabled,true);throw Error('Input: tag binding is missing');
 });
 await context.saveFlow();assert.equal(calls,1);assert.equal(context.state.flowDirty,true);assert.equal(context.state.flowSaving,false);
 assert.match(messages.at(-1),/Input: tag binding is missing/);assert.doesNotMatch(messages.at(-1),/Check Redundancy setup/);
});
test('edits made while a Save runs are retained and remain unsaved',async()=>{
 let finish;const pending=new Promise(resolve=>{finish=resolve;});const {context,draft,messages}=editor(()=>pending);
 let preserve;context.refreshFlowTab=async options=>{preserve=options.preserveDraft;};
 const saving=context.saveFlow();draft.name='More edits';context.state.flowEditVersion++;
 finish({ok:true});await saving;
 assert.equal(draft.name,'More edits');assert.equal(context.state.flowDirty,true);assert.equal(preserve,true);
 assert.equal(messages.at(-1),'Saved. Additional edits are not saved.');
});
test('successful Save clears unsaved state and uses no dialog',async()=>{
 const {context,messages}=editor(async()=>({ok:true}));await context.saveFlow();
 assert.equal(context.state.flowDirty,false);assert.equal(messages.at(-1),'Saved and running.');
 const html=fs.readFileSync(`${__dirname}/../public/index.html`,'utf8');
 assert.match(html,/id="flowSaveBtn"[^>]*>Save</);assert.doesNotMatch(html,/id="flow(Mode|DeployBtn|RevertBtn|DisableBtn)"/);
 const setup=fs.readFileSync(`${__dirname}/../public/redundancy-control-setup.js`,'utf8');assert.doesNotMatch(setup,/function edit\(|options\.change|Keep this window open/);
});
