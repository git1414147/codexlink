const assert=require('node:assert/strict'),fs=require('node:fs'),vm=require('node:vm');
const path=require('node:path');
const raw=fs.readFileSync(path.join(__dirname,'../public/codex-ui.js'),'utf8');
const exposed=raw.replace(/\}\)\(\);\s*$/, 'window.test={event,selection,questionList,replyKeys};\n})();');
class Node {
  constructor(){this.children=[];this.value='';this.dataset={};this.hidden=false;this.scrollTop=0;this.scrollHeight=100;this.clientHeight=100;this.open=false;
    const classes=new Set();
    this.classList={toggle:(name,on)=>on?classes.add(name):classes.delete(name),contains:name=>classes.has(name)};
  }
  setAttribute(){}
  append(...nodes){for(const n of nodes){if(n instanceof Node){n.parentNode=this;this.children.push(n);}}}
  prepend(node){if(node.fragment){for(const c of node.children)c.parentNode=this;this.children.unshift(...node.children);}else this.children.unshift(node);}
  after(n){const p=this.parentNode;n.parentNode=p;p.children.splice(p.children.indexOf(this)+1,0,n);}
  replaceChildren(...items){for(const n of this.children)n.parentNode=null;this.children=[];this.append(...items);}
  querySelectorAll(){return [];}
  querySelector(){return null;}
  addEventListener(){}
  get firstElementChild(){return this.children[0];}
  getBoundingClientRect(){return {top:0};}
  showModal(){this.open=true;this.shown=(this.shown||0)+1;}
  close(){this.open=false;}
}
function tab(history,storage=new Map(),turnStatus="completed"){
 const nodes=new Map(),sent=[];
 const node=id=>{if(!nodes.has(id))nodes.set(id,new Node());return nodes.get(id);};
 const sessionStorage={getItem:k=>storage.get(k)||null,setItem:(k,v)=>storage.set(k,v),removeItem:k=>storage.delete(k)};
 const thread={id:'thread-a',name:'测试'};
 const context={
   document:{getElementById:node,addEventListener(){},createElement(){return new Node();},createDocumentFragment(){return Object.assign(new Node(),{fragment:true});}},
   window:{addEventListener(){},clAccount:{signed:true,accept(value){this.signed=value;}}},location:{href:'https://localhost/'},URL,TextEncoder,sessionStorage,localStorage:sessionStorage,siteRole:'admin',adminView:()=>true,
   sessionReady:new Promise(()=>{}),setInterval(){},setTimeout(){return 1;},clearTimeout(){},notice(){},Option:class {},
   WebSocket:class {
     static OPEN=1;static CLOSED=3;
     constructor(){this.readyState=1;context.connection=this;}
     send(text){
       const msg=JSON.parse(text);
       sent.push(msg);
       if(!msg.id)return;
       const results={
         'account/read':{account:context.window.clAccount.signed?{}:null},'thread/list':{data:[thread]},'thread/read':{thread},'thread/turns/list':{data:[{id:'turn-a',status:turnStatus,items:history}]},
         'thread/resume':{thread},'project/list':{data:[]},'model/list':{data:[]},'account/rateLimits/read':{},
         'turn/start':{turn:{status:'completed'}},'codexlink/answer':{}
       };
       queueMicrotask(()=>this.onmessage({data:JSON.stringify({id:msg.id,result:results[msg.method]||{}})}));
     }
     close(){this.readyState=3;this.onclose();}
   },
   api:async()=>({bots:[]})
 };
 vm.runInNewContext(exposed,context);
 return {context,node,api:context.window.test,sent,thread,dialog:node('codex-question')};
}
const agent={type:'agentMessage',id:'item-a',text:'选择一个选项',questions:[{title:'地区',options:['甲','乙']}]};
const key=JSON.stringify(['request_user_input_async',agent.id,0]);
const receipt={type:'userMessage',id:'reply-a',content:[{type:'text',text:'<send_user_message_question_reply>\n'+JSON.stringify([{questionItemId:key,question:'地区',answer:'乙'}])+'\n</send_user_message_question_reply>'}]};
const question={id:20,method:'item/tool/requestUserInput',params:{threadId:'thread-a',turnId:'turn-a',itemId:'blocking-a',questions:[{id:'q1',question:'是否继续'}]}};
const resolved={method:'serverRequest/resolved',params:{threadId:'thread-a',requestId:20}};
async function enter(t){t.context.window.openCodexPanel();await t.context.connection.onopen();}
(async()=>{
 const unsigned=tab([]);
 unsigned.context.window.clAccount.signed=false;
 await enter(unsigned);
 assert(!unsigned.sent.some(x=>x.method==='thread/list'),'signed-out visits must wait for login');
 const storage=new Map();
 const ended=tab([],storage);
 await enter(ended);
 const previous={...agent,id:'previous-question'};
 ended.api.event({method:'item/completed',params:{threadId:'thread-a',turnId:'turn-before',item:previous}});
 ended.dialog.close();
 ended.api.event({method:'item/completed',params:{threadId:'thread-a',turnId:'turn-a',item:agent}});
 assert.equal(ended.dialog.open,true);
 ended.api.event(question);
 ended.api.event(resolved);
 const interrupted={method:'turn/completed',params:{threadId:'thread-a',
   turn:{id:'turn-a',status:'interrupted',items:[agent]}}};
 ended.api.event(interrupted);
 assert.deepEqual(Array.from(ended.api.questionList('thread-a'),q=>q.state),['pending','stopped','stopped']);
 assert.equal(ended.dialog.open,false);
 const shown=ended.dialog.shown;
 ended.api.event(question);
 ended.api.event(resolved);
 assert.equal(ended.dialog.shown,shown,'a late replay cannot reopen a stopped question');
 assert.equal(ended.api.questionList('thread-a')[2].state,'stopped');

 const restored=tab([agent],storage,'interrupted');
 await enter(restored);
 assert.equal(restored.dialog.shown,undefined,'interrupted history cannot reopen the popup');
 assert.deepEqual(Array.from(restored.api.questionList('thread-a'),q=>q.state),['stopped','stopped']);
 const cards=restored.node('codex-message-rows').children.filter(el=>el.className==='codex-item codex-question-record');
 assert.equal(cards.length,2);
 assert.ok(cards.every(card=>card.children[1].textContent==='已停止'&&card.children[3].hidden));

 const answered=tab([agent,receipt],new Map(),'interrupted');
 await enter(answered);
 assert.equal(answered.api.questionList('thread-a')[0].state,'answered','a real answer takes precedence');
 assert.equal(answered.dialog.shown,undefined);
 const completed=tab([agent]);
 await enter(completed);
 assert.equal(completed.api.questionList('thread-a')[0].state,'pending');
 assert.equal(completed.dialog.open,true,'normal completion leaves the question pending');
 console.log('Interrupted questions settle per turn, remain stopped after reload, and never reopen.');
})().catch(err=>{console.error(err);process.exitCode=1;});
