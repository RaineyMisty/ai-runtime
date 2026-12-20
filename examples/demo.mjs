import {RuntimeClient} from '../sdk/typescript/index.ts'
import {readFileSync} from 'node:fs'
import assert from 'node:assert/strict'

const secrets = JSON.parse(readFileSync(process.argv[3] ?? 'examples/demo.secret.json'))
const api = new RuntimeClient(process.argv[2] ?? 'http://127.0.0.1:8080', secrets.clients.demo)
const scenarios = {
  sensor: {material: {temperature: 93}, actions: ['inspect']},
  research: {material: {unreviewed: 3}, actions: ['review']}
}
const ids = new Map()
for (const id of Object.keys(scenarios)) {
  await api.agent(id, {version: 1})
  const t = await api.event(id, {event_id: 'demo-v1', version: 1, type: 'changed'})
  ids.set(t.task_id, id)
}
const end = Date.now() + 70000
while (ids.size && Date.now() < end) {
  for (const [tid, id] of ids) {
    const t = await api.get(tid)
    if (t.state === 'accepted') {
      assert.equal(t.result.action, scenarios[id].actions[0])
      assert.equal(t.ack.commit_ref, 'demo-' + tid)
      console.log(id, tid, t.result.action, t.state)
      ids.delete(tid)
    } else if (['Failed','Expired','stale'].includes(t.state)) throw new Error(JSON.stringify(t))
  }
  if (ids.size) await api.consume(async w => {
    assert.equal(ids.get(w.task_id), w.agent_id)
    return {...scenarios[w.agent_id], read_set: {rev: w.version}}
  }, async w => {
    assert.equal(w.result.read_set.rev, 1)
    assert.equal(w.result.action, scenarios[ids.get(w.task_id)].actions[0])
    return {status: 'accepted', commit_ref: 'demo-' + w.result.result_id}
  })
}
assert.equal(ids.size, 0)
