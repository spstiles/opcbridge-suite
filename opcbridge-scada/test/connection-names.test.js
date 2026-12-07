const test=require('node:test');
const assert=require('node:assert/strict');
const vm=require('node:vm');
const source=require('node:fs').readFileSync(require('node:path').join(__dirname,'../public/app.js'),'utf8');
test('health can show the runtime name before the config cache loads and supports older connection files', () => {
 const c=vm.createContext({state:{connFiles:[],connObjCache:new Map()},MEMORY_CONNECTION_ID:'_memory',
   connectionIdForConnFilePath:()=> 'connection_123'});
 vm.runInContext(source.slice(source.indexOf('function displayConnectionName('),source.indexOf('function displaySystemTagName(')),c);
 assert.equal(c.displayConnectionName('connection_123','Pump Station'), 'Pump Station');
 c.state.connFiles=[{path:'connections/station.json'}];
 c.state.connObjCache.set('connections/station.json',{name:'Legacy Pump Station'});
 assert.equal(c.displayConnectionName('connection_123'), 'Legacy Pump Station');
 assert.equal(c.displayConnectionName('connection_123','connection_123'), 'Legacy Pump Station');
});
test('friendly connection names reject case/space duplicates and allow self-renames and deleted names',async()=>{
 const c=vm.createContext({state:{connFiles:[{path:'a'},{path:'b'}],workspaceDeletePaths:new Set()},
 getConnObjForPath:async path=>path==='a'?{id:'a',description:' Field Ops '}:{id:'b'}});
 vm.runInContext(source.slice(source.indexOf('async function validateUniqueConnectionName('),source.indexOf('async function saveEditedDeviceFromModal()')),c);
 await assert.rejects(vm.runInContext('validateUniqueConnectionName("field OPS")',c),/already in use/);
 await assert.rejects(vm.runInContext('validateUniqueConnectionName(" B ")',c),/already in use/);
 await vm.runInContext('validateUniqueConnectionName("Field Ops", "a")',c);
 c.state.workspaceDeletePaths.add('a');
 await vm.runInContext('validateUniqueConnectionName("Field Ops")',c);
});

test('Live Tags write errors identify the friendly target without exposing its internal ID', () => {
  const context = vm.createContext({});
  const start = source.indexOf('function liveTagWriteError(');
  vm.runInContext(source.slice(start, source.indexOf('async function writeLiveTag(', start)), context);

  const id = 'connection_abc123';
  assert.equal(
    context.liveTagWriteError(`Connection/tag not found for write: [${id}].LabValue0`, id, 'TestServer'),
    'This connection or tag is unavailable on the current server. Reload SCADA and select the tag again.'
  );
  assert.equal(
    context.liveTagWriteError(`Write failed for [${id}].LabValue0: timed out`, id, 'TestServer'),
    'Write failed for [TestServer].LabValue0: timed out'
  );
  const denied = 'PLC write denied: no confirmed active role.';
  assert.equal(context.liveTagWriteError(denied, id, 'TestServer'), denied);
});
