export type Tier = 'L1' | 'L2' | 'L3'
export type Schema = {
  type: 'string' | 'integer' | 'number' | 'boolean' | 'array' | 'object' | 'null'
  properties?: Record<string, Schema>
  required?: string[]
  additionalProperties?: boolean
  items?: Schema
  enum?: unknown[]
  minimum?: number
  maximum?: number
  minItems?: number
  maxItems?: number
  minLength?: number
  maxLength?: number
  version?: string
  title?: string
  description?: string
  $id?: string
}
export type Output = ({mode:'text'} | {mode:'choice',choices:string[]} |
  {mode:'structured',schema:Schema} |
  {mode:'tool_call',tools:{name:string,description?:string,parameters:Schema}[]}) & {schema_version?:string}
export type Policy = {
  compute?: {
    preferred_tier?: Tier, maximum_tier?: Tier, max_input_tokens?: number, max_output_tokens?: number
    required_capabilities?: string[], max_cost_micro_usd?: number,
    pool?: 'interactive'|'emergency'|'standard'|'bulk'|'deferred'|'idle'
  }
  execution?: { timeout_ms?: number, max_attempts?: number, allow_escalation?: boolean }
  privacy?: { allow_cloud: boolean }
}
export type Direct = Policy & {instruction:string, input:unknown, output:Output, read_set?:unknown}
export type Skill = Policy & {
  id:string, version:string, input:{schema:Schema}, instruction:{system?:string,template:string}, output:Output
}
export type Invocation = {skill:string, version?:string, input:unknown, read_set?:unknown, privacy?:{allow_cloud:boolean}}
export type Result<T=unknown> = {
  request_id:string, state:'Queued'|'Running'|'Retry'|'Completed'|'Failed'|'TimedOut'|'Cancelled'|'Unknown'
  output?:T, error?:string, output_expired?:boolean, tier:Tier, attempt:number, skill_version?:string
  usage?:{input:number,output:number}, read_set?:unknown
}
export type Member = {agent_id:string,weight?:number,period_ticks?:number}
export type Group = {
  group_id:string, members?:Member[], mode?:'independent_rate'|'fixed_density'|'shuffle_epoch'
  seed?:number, mean_ticks?:number, period_ticks?:number, density?:number, clock?:'realtime'|'simulation'|'external'
  threshold?:number, cooldown_ticks?:number, decay_per_tick?:number, stochastic?:boolean
}
export type Agent = {revision:number, weight?:number, groups?:string[], metadata_ref?:string,
  resource_profile?:string, status?:'active'|'disabled', skills?:{skill:string,version:string}[]}
export type Page = {
  request_id:string, group_id:string, next_revision:number, tick:number, next_cursor?:number
  activations:{agent_id:string,kind:string,offset_ticks:number}[]
}
export class RuntimeError extends Error {
  status:number
  requestId:string
  constructor(status:number,id:string,message:string) {
    super(message)
    this.status=status
    this.requestId=id
  }
}
const path = (id:string) => {
  if (!/^[a-zA-Z0-9_.-]{1,128}$/.test(id) || id==='.' || id==='..') throw new TypeError('invalid identifier')
  return id
}
export class RuntimeClient {
  base:string
  token:string
  constructor(base:string,token:string) {
    this.base=base.replace(/\/$/,'')
    this.token=token
  }
  async request<T=any>(method:string,url:string,body?:unknown,id:string=crypto.randomUUID(),asyncJob=false):Promise<T> {
    const data=body===undefined ? undefined : JSON.stringify(body)
    for(let i=0;;i++) {
      let res:Response
      try {
        res=await fetch(this.base+'/v2/'+url,{method,body:data,headers:{
          authorization:'Bearer '+this.token,'content-type':'application/json',
          'Idempotency-Key':id,...(asyncJob?{Prefer:'respond-async'}:{})},
          redirect:'error',signal:AbortSignal.timeout(65000)})
      } catch {
        if(i>=2) throw new RuntimeError(0,id,'transport outcome unknown')
        await new Promise(resolve=>setTimeout(resolve,150*2**i))
        continue
      }
      const value=await res.json()
      if(res.ok)return value as T
      if(i>=2||![429,503].includes(res.status))throw new RuntimeError(res.status,id,value.error)
      await new Promise(resolve=>setTimeout(resolve,1000))
    }
  }
  agent(id:string,spec:Agent){return this.request('PUT','agents/'+path(id),spec)}
  agents(items:(Agent & {id:string})[]){return this.request('POST','agents:batch',{items})}
  getAgent(id:string){return this.request('GET','agents/'+path(id))}
  createGroup(group:Group){return this.request('POST','activation/groups',group)}
  group(id:string){return this.request('GET','activation/groups/'+path(id))}
  updateGroup(id:string,policy:Partial<Group>){return this.request('PUT','activation/groups/'+path(id),policy)}
  member(id:string,agent:string,options:Omit<Member,'agent_id'>={}){return this.request('PUT','activation/groups/'+path(id)+'/members/'+path(agent),options)}
  removeMember(id:string,agent:string){return this.request('DELETE','activation/groups/'+path(id)+'/members/'+path(agent))}
  sample(group_id:string,id?:string){return this.request<Page>('POST','activation/sample',{group_id},id)}
  signal(group_id:string,agent_id:string,value:number,id?:string){return this.request<Page>('POST','activation/signals',{group_id,agent_id,value},id)}
  drain(group_id:string,id?:string){return this.request<Page>('POST','activation/drain',{group_id},id)}
  advance(group_id:string,delta_ticks:number,id:string,cursor=0,page_size=128){
    return this.request<Page>('POST','activation/advance',{group_id,delta_ticks,cursor,page_size},id)
  }
  async *pages(group:string,delta:number,id:string,pageSize=128){
    let cursor=0
    do{
      const page=await this.advance(group,delta,id,cursor,pageSize)
      yield page
      cursor=page.next_cursor??0
    }while(cursor)
  }
  publish(skill:Skill){return this.request('POST','skills',skill)}
  validate(skill:Skill){return this.request('POST','skills:validate',skill)}
  skill(id:string){return this.request('GET','skills/'+path(id))}
  deprecate(skill:string,version:string){return this.request('POST','skills/'+path(skill)+'/versions/'+path(version)+':deprecate')}
  deleteSkill(skill:string,version:string){return this.request('DELETE','skills/'+path(skill)+'/versions/'+path(version))}
  bind(agent:string,skill:string,version:string){return this.request('PUT','agents/'+path(agent)+'/skills/'+path(skill),{version})}
  unbind(agent:string,skill:string){return this.request('DELETE','agents/'+path(agent)+'/skills/'+path(skill))}
  models(){return this.request('GET','models')}
  estimate(req:Direct|(Invocation&{agent_id:string})){return this.request('POST','inference/estimate',req)}
  infer<T=unknown>(req:Direct,id?:string,asyncJob=false){return this.request<Result<T>>('POST','infer',req,id,asyncJob)}
  invoke<T=unknown>(agent:string,req:Invocation,id?:string,asyncJob=false){
    return this.request<Result<T>>('POST','agents/'+path(agent)+'/invoke',req,id,asyncJob)
  }
  batch(items:{request_id:string,agent_id?:string,request:Direct|Invocation}[],asyncJob=false){
    return this.request('POST','infer:batch',{items},undefined,asyncJob)
  }
  get<T=unknown>(id:string){return this.request<Result<T>>('GET','requests/'+path(id))}
  cancel(id:string){return this.request('POST','requests/'+path(id)+':cancel')}
}
