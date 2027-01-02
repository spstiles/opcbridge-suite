const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const path = require('node:path');
const source = fs.readFileSync(path.join(__dirname,'../public/redundancy-control-setup.js'),'utf8');
function editWith(callback) {
 const context = vm.createContext({root:{document:{getElementById:()=>null}},open:options=>{callback(options);return Promise.resolve();}});
 const from=source.indexOf('  function edit(options, change)');
 vm.runInContext(source.slice(from,source.indexOf('  root.RedundantControlSetup',from)),context);
 return context.edit({},{});
}
test('closing a failed save preserves the actual server error and status',async()=>{
 const failure=Object.assign(new Error('Flow Input: tag binding is missing'),{status:400});
 await assert.rejects(editWith(options=>options.onClose(failure,{pending:false,startUnconfirmed:false})),error=>{
  assert.match(error.message,/Flow Input: tag binding is missing/);
  assert.doesNotMatch(error.message,/Check Redundancy setup/);
  assert.equal(error.cause,failure);assert.equal(error.status,400);return true;
 });
});
test('pending or unconfirmed saves keep recovery guidance alongside the original error',async()=>{
 await assert.rejects(editWith(options=>options.onClose(new Error('Runtime reload timed out'),{pending:true,startUnconfirmed:false})),error=>{
  assert.match(error.message,/Runtime reload timed out/);assert.match(error.message,/pending operation/);return true;
 });
});
test('cancelling preparation cannot be reported as a successful save',async()=>{
 await assert.rejects(editWith(options=>options.onComplete({phase:'cancelled',candidate_revision:'not-installed'})),/preparation was cancelled/);
 const plan={phase:'completed',candidate_revision:'installed'};
 assert.equal(await editWith(options=>options.onComplete(plan)),plan);
});
