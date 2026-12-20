import {RuntimeClient} from '../sdk/typescript/index.ts'
import {readFileSync} from 'node:fs'
import assert from 'node:assert/strict'
const credentials=JSON.parse(readFileSync(process.argv[3]??'examples/demo.secret.json'))
const client=new RuntimeClient(process.argv[2]??'http://127.0.0.1:8080',credentials.clients.demo)
const sensor={id:'equipment',version:'1.0.0',
  input:{schema:{type:'object',properties:{reading:{type:'number'}},required:['reading']}},
  instruction:{template:'Evaluate the reading {{reading}}'},
  output:{mode:'structured',schema:{type:'object',properties:{checks:{type:'array',minItems:1,
    items:{type:'object',properties:{code:{type:'string',enum:['inspect']}},required:['code']}}},required:['checks']}}}
const research={id:'abstract',version:'1.0.0',
  input:{schema:{type:'object',properties:{title:{type:'string'}},required:['title']}},
  instruction:{template:'Review {{title}}'},output:{mode:'text'}}
for (const s of [sensor,research]) {
  await client.validate(s)
  await client.publish(s)
  await client.agent(s.id,{revision:1})
  await client.bind(s.id,s.id,s.version)
}
const group='demo'
try {
  await client.createGroup({group_id:group,seed:5,mean_ticks:5,members:[{agent_id:'equipment',period_ticks:2},{agent_id:'abstract'}]})
} catch(e){if(e.status!==409)throw e}
const events=[]
for await(const page of client.pages(group,10,'demo-time',3)) events.push(...page.activations)
assert.ok(events.length>=5)
assert.equal((await client.group(group)).tick,10)
assert.equal((await client.sample(group,'demo-sample')).activations.length,1)
const signal=await client.signal(group,'equipment',1,'demo-signal')
assert.equal(signal.activations[0].kind,'threshold')
assert.equal((await client.getAgent('abstract')).skills[0].version,research.version)
assert.equal((await client.skill('equipment')).versions[0].bindings,1)
assert.ok((await client.models()).models.some(m=>m.capabilities.structured))
const direct={instruction:'Return the supplied input.',input:'ready',output:{mode:'text'}}
assert.ok((await client.estimate(direct)).recommended_tier)
assert.equal((await client.infer(direct,'direct-demo')).output,'ready')
const batch=await client.batch([
  {request_id:'choice-demo',request:{...direct,output:{mode:'choice',choices:['ok']}}},
  {request_id:'tool-demo',request:{...direct,output:{mode:'tool_call',
    tools:[{name:'inspect',parameters:{type:'object',properties:{}}}]}}}
])
assert.equal(batch.items[0].result.output,'ok')
assert.equal(batch.items[1].result.output.name,'inspect')
const a=await client.invoke('equipment',{skill:sensor.id,input:{reading:92}},'equipment-demo')
const b=await client.invoke('abstract',{skill:research.id,input:{title:'Cellular automata'}},'abstract-demo')
assert.equal(a.output.checks[0].code,'inspect')
assert.equal(b.output,'Review Cellular automata')
assert.equal((await client.get(b.request_id)).state,'Completed')
console.log(a.request_id,a.output.checks[0].code)
console.log(b.request_id,b.output)
