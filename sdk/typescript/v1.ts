export type Context = {
  material: unknown
  read_set: Record<string, unknown>
  actions: string[]
  allow_cloud?: boolean
  min_tier?: 1 | 2 | 3
}
export type Receipt = { status: 'accepted' | 'rejected' | 'stale' | 'expired', commit_ref?: string }
export type Work = {
  kind: 'context' | 'result'
  task_id: string
  agent_id: string | null
  cursor: number
  nonce?: string
  version?: number
  result?: { result_id: string, action: string, read_set: Record<string, unknown> }
}

export class RuntimeClient {
  base: string
  token: string
  constructor(base: string, token: string) {
    this.base = base
    this.token = token
  }
  async request(method: string, path: string, body?: unknown, key?: string) {
    for (let i = 0; ; ++i) {
      const res = await fetch(this.base + path, {
        method, body: body === undefined ? undefined : JSON.stringify(body),
        headers: { authorization: 'Bearer ' + this.token, 'content-type': 'application/json',
                   ...(key ? { 'idempotency-key': key } : {}) },
        redirect: 'error', signal: AbortSignal.timeout(15000)
      }).catch(e => { if (i >= 3) throw e })
      if (res?.ok) return await res.json()
      if (res && (i >= 3 || ![429, 503].includes(res.status)))
        throw new Error('Runtime HTTP ' + res.status + ' ' + await res.text())
      await res?.body?.cancel()
      await new Promise(resolve => setTimeout(resolve, 250 * 2 ** i))
    }
  }
  agent(id: string, spec: {version: number, profile?: string, period_sim_seconds?: number}) {
    return this.request('PUT', '/v1/agents/' + encodeURIComponent(id), spec)
  }
  event(id: string, event: {event_id: string, type: string, version: number, parent_result_id?: string}) {
    return this.request('POST', '/v1/agents/' + encodeURIComponent(id) + '/events', event)
  }
  async task(key: string, context: Context, waitMs = 0) {
    const receipt = await this.request('POST', '/v1/tasks', {context}, key)
    const until = Date.now() + waitMs
    while (Date.now() < until) {
      const task = await this.get(receipt.task_id)
      if (task.result || ['Expired','Failed','Cancelled'].includes(task.state)) return task
      await new Promise(resolve => setTimeout(resolve, 50))
    }
    return receipt
  }
  get(id: string) { return this.request('GET', '/v1/tasks/' + id) }
  poll(cursor = 0, wait_ms = 1000): Promise<{items: Work[], cursor: number}> {
    return this.request('POST', '/v1/work:poll', {cursor, wait_ms})
  }
  ack(id: string, receipt: Receipt) {
    return this.request('PUT', '/v1/results/' + id + '/ack', receipt)
  }
  // Commit must check read_set and deduplicate result_id in the application transaction.
  async consume(context: (w: Work) => Promise<Context>, commit: (w: Work) => Promise<Receipt>) {
    const {items} = await this.poll()
    for (const w of items) {
      if (w.kind === 'context') {
        await this.request('PUT', '/v1/tasks/' + w.task_id + '/context',
                           {nonce: w.nonce, context: await context(w)})
      } else {
        await this.ack(w.result!.result_id, await commit(w))
      }
    }
    return items.length
  }
}
