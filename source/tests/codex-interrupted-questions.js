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
  insert(node,index){
    if(node.parentNode)node.parentNode.children.splice(node.parentNode.children.indexOf(node),1);
    node.parentNode=this;
    this.children.splice(index,0,node);
  }
  append(...nodes){for(const n of nodes)if(n instanceof Node)this.insert(n,this.children.length);}
  prepend(node){
    const children=node.fragment?[...node.children]:[node];
    children.forEach((child,i)=>this.insert(child,i));
  }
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
function tab(history,storage=new Map(),turnStatus="completed",historyItems,turnResult,delayed={}){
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
         'account/read':{account:context.window.clAccount.signed?{}:null},'thread/list':{data:[thread]},'thread/read':{thread},'thread/turns/list':{data:[{id:'turn-a',status:turnStatus,items:history,itemsView:historyItems?'summary':'full'}]},
         'thread/resume':{thread},'project/list':{data:[]},'model/list':{data:[{model:'test-model',isDefault:true,supportedReasoningEfforts:[]}]},'account/rateLimits/read':{},
         'turn/start':{turn:{status:'completed'}},'codexlink/answer':{}
       };
       const sendResult=result=>this.onmessage({data:JSON.stringify(result?.mockError
         ? {id:msg.id,error:{message:result.mockError}} : {id:msg.id,result})});
       if(delayed[msg.method]) delayed[msg.method](msg,results[msg.method]).then(sendResult);
       else if(msg.method==='thread/items/list' && historyItems) historyItems.then(sendResult);
       else if(msg.method==='turn/start' && turnResult) turnResult.then(sendResult);
       else queueMicrotask(()=>sendResult(results[msg.method]||{}));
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
 const origin = tab([
   {type:'userMessage',id:'web',content:[{type:'text',text:'from web'}]},
   {type:'userMessage',id:'qq',content:[{type:'text',text:'from QQ'},{type:'text',text:'<codexlink_qq_delivery>hidden</codexlink_qq_delivery>'}]},
   {...receipt,id:'qq-answer',content:[...receipt.content,{type:'text',text:'<codexlink_qq_origin/>'}]},
   {type:'userMessage',id:'qq-next',content:[{type:'text',text:'second QQ turn'},{type:'text',text:'<codexlink_qq_origin>/tmp/reply</codexlink_qq_origin>'}]}
 ]);
 await enter(origin);
 const rendered = origin.node('codex-message-rows').firstElementChild.children;
 assert.deepEqual(rendered.map(row=>row.children[0].textContent),['你','你 · QQ','你 · QQ','你 · QQ']);
 assert.deepEqual(rendered.map(row=>row.children[1].textContent),['from web','from QQ','地区：乙','second QQ turn']);
 let deliverItems;
 const delayedItems = new Promise(resolve=>deliverItems=resolve);
 const first = {type:'userMessage',id:'preview-first',content:[{type:'text',text:'first'}]};
 const middle = {type:'userMessage',id:'preview-middle',content:[{type:'text',text:'appended'}]};
 const last = {type:'agentMessage',id:'preview-last',text:'reply'};
 const deferredTool = {type:'commandExecution',id:'preview-tool',command:'example'};
 let acknowledgeSend;
 const sendResult = new Promise(resolve=>acknowledgeSend=resolve);
 let resumeThread, finishModels;
 const delayedResume = new Promise(resolve=>resumeThread=resolve);
 const delayedModels = new Promise(resolve=>finishModels=resolve);
 const staged = tab([first,last],new Map(),'completed',delayedItems,sendResult,{
   'thread/resume':()=>delayedResume,'model/list':(_msg,result)=>delayedModels.then(()=>result)
 });
 staged.thread.status = {type:'idle'};
 const opening = enter(staged);
 await new Promise(resolve=>setImmediate(resolve));
 const section = staged.node('codex-message-rows').firstElementChild;
 assert.deepEqual(section.children.map(row=>row.children[1].textContent),['first','reply']);
 assert.equal(staged.sent.find(x=>x.method==='thread/turns/list').params.itemsView,'summary');
 assert(staged.sent.some(x=>x.method==='thread/items/list'));
 assert.equal(staged.node('codex-send').disabled,false,'first message must enable sending with history, resume and models pending');
 assert.doesNotMatch(staged.node('codex-composer-status').textContent,/加载/);
 staged.node('codex-message').value='send during history';
 const sending = staged.node('codex-form').onsubmit({preventDefault(){}});
 const earlySend = staged.sent.find(x=>x.method==='turn/start');
 assert.equal(earlySend.params.input[0].text,'send during history');
 assert.equal(earlySend.params.model,undefined);
 staged.api.event({method:'item/completed',params:{threadId:'thread-a',turnId:'live-turn',
   item:{type:'agentMessage',id:'live-reply',text:'live reply'}}});
 assert.equal(staged.node('codex-message-rows').children[1].children[1].textContent,'live reply');
 deliverItems({data:[
   ...[first,middle,last].map(item=>({item})),
   {item:deferredTool,outputDeferred:true}
 ]});
 resumeThread({thread:staged.thread,model:'test-model'});
 finishModels();
 await opening;
 assert.equal(staged.node('codex-send').disabled,true,'finishing history must not unlock a pending send');
 acknowledgeSend({turn:{status:'completed'}});
 await sending;
 assert.equal(staged.node('codex-send').disabled,false);
 assert.equal(staged.node('codex-message-rows').children[1].children[1].textContent,'live reply');
 assert.deepEqual(section.children.slice(0,3).map(row=>row.children[1].textContent),['first','appended','reply']);
 assert.equal(section.children.length,4);
 assert(!staged.sent.some(x=>x.method==='thread/items/read'));
 let resumeUnloaded;
 const initiallyUnloaded = new Promise(resolve=>resumeUnloaded=resolve);
 const unloaded=tab([first],new Map(),'completed',undefined,undefined,{
   'thread/resume':()=>initiallyUnloaded
 });
 unloaded.thread.status={type:'notLoaded'};
 const openingUnloaded=enter(unloaded);
 await new Promise(resolve=>setImmediate(resolve));
 assert.equal(unloaded.node('codex-send').disabled,false);
 unloaded.node('codex-message').value='send as soon as thread opens';
 const sendingUnloaded=unloaded.node('codex-form').onsubmit({preventDefault(){}});
 assert.equal(unloaded.node('codex-composer-status').textContent,'正在发送');
 assert(!unloaded.sent.some(x=>x.method==='turn/start'));
 resumeUnloaded({thread:{...unloaded.thread,status:{type:'idle'}}});
 await Promise.all([openingUnloaded,sendingUnloaded]);
 assert(unloaded.sent.some(x=>x.method==='turn/start' && x.params.input[0].text==='send as soon as thread opens'));

 let firstDetails, moreDetails;
 const stalledFirst=new Promise(resolve=>firstDetails=resolve);
 const stalledMore=new Promise(resolve=>moreDetails=resolve);
 const detailsFirst=tab([],new Map(),'completed',undefined,undefined,{
   'thread/turns/list':async()=>({data:[
     {id:'turn-a',status:'completed',itemsView:'summary',items:[]},
     {id:'turn-b',status:'completed',itemsView:'summary',items:[]}
   ]}),
   'thread/items/list':msg=>msg.params.turnId==='turn-a'?stalledFirst:stalledMore
 });
 const openingDetails=enter(detailsFirst);
 await new Promise(resolve=>setImmediate(resolve));
 assert.equal(detailsFirst.node('codex-send').disabled,true);
 firstDetails({data:[{item:first}]});
 await new Promise(resolve=>setImmediate(resolve));
 assert.equal(detailsFirst.node('codex-send').disabled,false,'first rendered detail must unlock while older turns still load');
 assert.doesNotMatch(detailsFirst.node('codex-composer-status').textContent,/加载/);
 assert(detailsFirst.sent.some(x=>x.method==='thread/items/list' && x.params.turnId==='turn-b'));
 moreDetails({data:[]});
 await openingDetails;

 const orphan={id:'orphan-turn',status:'inProgress',items:[last],itemsView:'full'};
 const latest={id:'live-turn',status:'inProgress',items:[first],itemsView:'full'};
 const activeTurn=tab([],new Map(),'completed',undefined,undefined,{
   'thread/turns/list':async()=>({data:[latest,orphan]}),
   'turn/steer':async msg=>msg.params.expectedTurnId==='live-turn'
     ? {mockError:'expected active turn id `live-turn` but found `new-live-turn`'} : {}
 });
 activeTurn.thread.status={type:'active'};
 await enter(activeTurn);
 assert.equal(activeTurn.node('codex-send').textContent,'追加');
 activeTurn.node('codex-message').value='追加到实际回合';
 await activeTurn.node('codex-form').onsubmit({preventDefault(){}});
 assert.deepEqual(activeTurn.sent.filter(m=>m.method==='turn/steer').map(m=>m.params.expectedTurnId),
   ['live-turn','new-live-turn']);
 assert(!activeTurn.sent.some(m=>m.method==='turn/start'));

 const doneTurn=tab([],new Map(),'completed',undefined,undefined,{
   'thread/turns/list':async()=>({data:[{...latest,status:'completed'},orphan]})
 });
 doneTurn.thread.status={type:'idle'};
 await enter(doneTurn);
 assert.equal(doneTurn.node('codex-send').textContent,'发送');
 const endedMidSend=tab([],new Map(),'completed',undefined,undefined,{
   'thread/turns/list':async()=>({data:[latest,orphan]}),
   'turn/steer':async()=>({mockError:'no active turn to steer'})
 });
 endedMidSend.thread.status={type:'active'};
 await enter(endedMidSend);
 endedMidSend.node('codex-message').value='ended during send';
 await endedMidSend.node('codex-form').onsubmit({preventDefault(){}});
 assert.equal(endedMidSend.sent.filter(m=>m.method==='turn/steer').length,1);
 assert.equal(endedMidSend.sent.filter(m=>m.method==='turn/start').length,1);

 const upload=tab([first]);
 await enter(upload);
 let xhr, watchdog;
 upload.context.setTimeout=(fn,delay)=>{if(delay===30000)watchdog=fn; return 1;};
 upload.context.XMLHttpRequest=class {
   constructor(){xhr=this;this.upload={};}
   open(method,url){this.method=method;this.url=url;}
   setRequestHeader(){}
   send(body){this.body=body;}
   abort(){this.onabort();this.onloadend();}
 };
 const picker=upload.node('codex-attachment-picker');
 picker.files=[{name:'测试附件.jpg',size:100}];
 picker.onchange();
 const submitting=upload.node('codex-form').onsubmit({preventDefault(){}});
 const status=upload.node('codex-composer-status');
 assert.match(status.textContent,/0% · 上传 1\/1/);
 assert.equal(xhr.method,'POST');
 xhr.upload.onprogress({lengthComputable:true,loaded:50,total:100});
 assert.match(status.textContent,/50%/);
 xhr.upload.onload();
 assert.match(status.textContent,/100% · 待回执 1\/1/);
 watchdog();
 await submitting;
 assert.match(status.textContent,/等待网站确认超时/);
 assert.equal(upload.node('codex-draft-files').children.length,1);
 assert(!upload.sent.some(m=>m.method==='turn/start'));
 const resending=upload.node('codex-form').onsubmit({preventDefault(){}});
 xhr.status=201;
 xhr.response={id:'stored/测试附件.jpg'};
 xhr.onload();
 xhr.onloadend();
 await resending;
 assert.equal(upload.node('codex-draft-files').children.length,0);
 assert.equal(upload.sent.find(m=>m.method==='turn/start').params.input[0].id,'stored/测试附件.jpg');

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
 const cards=restored.node('codex-message-rows').children.flatMap(row=>[row,...row.children]).filter(el=>el.className==='codex-item codex-question-record');
 assert.equal(cards.length,2);
 assert.ok(cards.every(card=>card.children[1].textContent==='已停止'&&card.children[3].hidden));

 const answered=tab([agent,receipt],new Map(),'interrupted');
 await enter(answered);
 assert.equal(answered.api.questionList('thread-a')[0].state,'answered','a real answer takes precedence');
 assert.equal(answered.dialog.shown,undefined);
 const unrelated=tab([agent,{type:'userMessage',id:'ordinary',content:[{type:'text',text:'地区：乙'}]}]);
 await enter(unrelated);
 assert.equal(unrelated.api.questionList('thread-a')[0].state,'pending','ordinary text cannot answer a question');
 const completed=tab([agent]);
 await enter(completed);
 assert.equal(completed.api.questionList('thread-a')[0].state,'pending');
 assert.equal(completed.dialog.open,true,'normal completion leaves the question pending');
 console.log('Interrupted questions settle per turn, remain stopped after reload, and never reopen.');
})().catch(err=>{console.error(err);process.exitCode=1;});
