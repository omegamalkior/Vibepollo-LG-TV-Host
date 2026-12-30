'use strict';
// Executes the packaged control panel in a memory-only document and service bridge.
const vm = require('node:vm');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const root = process.argv[2] || path.join(__dirname, '../app');
const page = fs.readFileSync(path.join(root, 'index.html'),'utf8');
const script = page.match(/<script>([\s\S]*?)<\/script>/)[1];
const actions = ['start','stop','remove','controls','viewonly'];
const program = new vm.Script(script);
function panel(api) {
  const el={},calls=[],timers=new Map();let seq=0;
  for(const [_,id] of page.matchAll(/id="(\w+)"/g))el[id]={textContent:'',focus(){}};
  const obj={window:{}, document:{getElementById:id=>el[id]},
    setTimeout(fn,ms){timers.set(++seq,{fn,ms});return seq;}, clearTimeout(key){timers.delete(key);}};
  if(api)obj.window[api]=class {call(uri,json){
    assert.equal(uri,'luna://org.webosbrew.hbchannel.service/exec');
    calls.push({cmd:JSON.parse(json).command,respond:this.onservicecallback});
  }};
  program.runInNewContext(obj);
  return {el,calls,timers};
}
assert.match(panel(null).el.out.textContent,/unavailable/);
const ok=s=>JSON.stringify({returnValue:true,stdoutString:s,stderrString:''});
const errors=['bad json','null','{}',JSON.stringify({returnValue:false}),JSON.stringify({errorCode:4}),JSON.stringify({stdoutString:'   '}),JSON.stringify({stdoutString:'a',stderrString:42})];
let count=0;
for (const api of ['PalmServiceBridge','WebOSServiceBridge']) {
 const {el,calls,timers}=panel(api);
 assert.equal(calls.length,1);
 for (let i=0;i<20000;i++) {
   if(i)el.refresh.onclick();
   const query=calls.at(-1);
   assert.match(query.cmd,/vibepollo\.sh status$/);
   const stale=[...timers.values()][0];
   assert.equal(stale.ms,8000);
   const action=actions[i%actions.length];
   el[action].onclick();
   const request=calls.at(-1);
   assert.notEqual(query,request);
   assert.ok(request.cmd.endsWith('vibepollo.sh '+action+' 2>&1'));
   assert.ok(!request.cmd.includes(';'));
   const n=calls.length;
   for (const other of actions)el[other].onclick();
   el.refresh.onclick();
   query.respond(ok('stale'));
   stale.fn();
   assert.equal(calls.length,n);
   assert.match(el.out.textContent,/progress/);
   assert.equal(timers.size,1);
   const current=[...timers.values()][0];
   assert.equal(current.ms,12000);
   const mode=Math.floor(i/actions.length)%4;
   if (mode===0) request.respond(ok('confirmed '+action));
   if (mode===1) request.respond(errors[Math.floor(i/20)%errors.length]);
   if (mode===2) current.fn();
   if (mode===3) request.respond(ok('Stop failed. Startup settings and registration kept.'));
   const shown=el.out.textContent;
   if(mode===0)assert.equal(shown,'confirmed '+action);
   if(mode===1||mode===2)assert.match(shown,/state unknown/);
   if(mode===3)assert.match(shown,/Stop failed/);
   request.respond(ok('too late')); query.respond(ok('stale')); current.fn();
   assert.equal(shown,el.out.textContent);
   assert.equal(timers.size,0);
   count++;
 }
}
console.log('Panel PASS',count,'simulated action sequences, two service bridges, malformed and late replies, duplicate commands and timeout recovery.');
