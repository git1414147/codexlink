(() => {
  const el = id => document.getElementById(id);
  const panel = el('codex-panel');
  const note = (id, value, error=false) => {
    el(id).textContent=value; el(id).classList.toggle('error',error);
  };
  let fetching=false, changing=false, lastCheck=0, stage='';
  const account = window.clAccount = {signed:false,checked:false,check,accept:signed=>render({signed})};
  function render(a) {
    if (typeof a?.signed !== 'boolean') throw new Error('登录状态未知');
    const becameSigned=!account.signed && a.signed;
    el('cl-login').classList.remove('cl-checking');
    account.checked=true;account.signed=a.signed;stage=a.step || '';
    panel.classList.toggle('cl-locked',!a.signed);el('cl-login').hidden=a.signed;
    if(a.signed){el('cl-code').textContent='';el('cl-auth-link').removeAttribute('href');if(becameSigned)window.openCodexPanel?.();return;}
    const top=panel.getBoundingClientRect().top+window.scrollY;
    if(top>0)panel.style.setProperty('--cl-top',Math.round(top)+'px');
    const waiting=stage==='waiting', starting=stage==='starting', admin=adminView();
    el('cl-login-description').textContent=!admin?'请联系管理员，在这台设备上登录 Codex。':waiting?
      '在授权页登录你的账户，输入下方授权码。完成后这里会自动打开对话。':'使用你的 ChatGPT 账户授权这台 CodexLink。';
    for(const [i,step] of [...el('cl-login').querySelectorAll('li')].entries()){
      step.classList.toggle('current',i===(waiting?1:0));step.classList.toggle('done',waiting && i===0);
    }
    el('cl-login-start').hidden=!admin || waiting || starting;
    el('cl-login-cancel').hidden=!admin || !(waiting || starting);el('cl-code-box').hidden=!admin || !waiting;
    el('cl-auth-link').hidden=!admin || !waiting;el('cl-code').textContent=admin && waiting?a.code:'';
    if(admin && waiting)el('cl-auth-link').href=a.url;else el('cl-auth-link').removeAttribute('href');
    el('cl-login-start').textContent=stage==='failed'?'重新获取授权码':'获取授权码';
    note('cl-login-status',starting?'正在向 OpenAI 获取授权码…':waiting?'正在等待授权…':stage==='failed'?'授权未完成。请检查代理连接，或重新获取授权码。':'',stage==='failed');
  }
  async function check(){
    if(!siteRole || panel.hidden || fetching || changing)return;
    fetching=true; lastCheck=Date.now();
    try{render(await api('codex/login/status'));}
    catch(e){if(!account.signed){el('cl-login-description').textContent='暂时无法读取 Codex 的登录状态。';note('cl-login-status','正在重试，请检查设备服务。',true);}}
    finally{fetching=false;}
  }
  async function loginAction(action){
    if(!adminView() || changing)return;
    changing=true;
    const buttons=[el('cl-login-start'),el('cl-login-cancel')];buttons.forEach(b=>b.disabled=true);
    try{render(await api('codex/login/'+action,{}));}
    catch(e){note('cl-login-status',e.message,true);}
    finally{changing=false;buttons.forEach(b=>b.disabled=false);}
  }
  el('cl-login-start').onclick=()=>loginAction('start');
  el('cl-login-cancel').onclick=()=>loginAction('cancel');
  el('cl-copy').onclick=async()=>{try{await navigator.clipboard.writeText(el('cl-code').textContent);note('cl-login-status','授权码已复制，完成授权后请返回此页。');}catch{note('cl-login-status','请选中上方授权码并复制。');}};
  const dialog=el('cl-sub-dialog');let sub=null, picked=new Set(), mode='', working=false;
  function summary(s){
    sub=s;el('cl-sub-summary').textContent=s.configured?'已选 '+s.selected.length+' / '+s.routes.length+' 条路线':'尚未添加订阅';
    el('cl-sub-edit').textContent=s.configured?'更改订阅':'添加订阅';
    el('cl-sub-edit').disabled=working;
    el('cl-sub-refresh').disabled=working || !s.configured;el('cl-sub-pick').disabled=working || !s.configured;
  }
  async function readSub(){
    if(!adminView() || working || dialog.open)return;
    try{summary(await api('proxy/subscription/status'));note('cl-sub-status','');}
    catch(e){note('cl-sub-status',e.message,true);el('cl-sub-edit').disabled=false;}
  }
  function count(){el('cl-route-count').textContent='已选 '+picked.size+' / '+sub.routes.length;el('cl-save').disabled=picked.size===0;}
  const routeList=el('cl-routes');
  const latencyButton=el('cl-latency-test'), latencyResults=new Map(), codexResults=new Map(), latencyBadges=new Map();
  const latencyLabels={timeout:'超时',unreachable:'无法直连',unsupported:'不支持 TCP'};
  let latencyRun=0;

  function renderLatency(index){
    const badges=latencyBadges.get(index), result=latencyResults.get(index);
    if(!badges)return;
    const {badge,codexBadge}=badges;
    badge.hidden=!result;
    badge.dataset.status=result?.status || '';
    badge.textContent=!result?'':result.status==='ok'?result.ms+' ms':latencyLabels[result.status] || '';
    const codexStatus=codexResults.get(index)?.status;
    codexBadge.hidden=codexStatus!=='denied' && codexStatus!=='unknown';
    codexBadge.dataset.status=codexStatus || '';
    codexBadge.textContent=codexStatus==='denied'?'不支持 Codex':codexStatus==='unknown'?'Codex 未确认':'';
  }

  function cancelLatency(){
    latencyRun++;
    latencyButton.disabled=false;
    latencyButton.textContent='测试节点';
  }

  latencyButton.onclick=async()=>{
    if(working || !adminView() || !sub?.routes.length)return;
    const run=++latencyRun, {routes,revision}=sub;
    latencyButton.disabled=true;
    latencyButton.textContent='测试中…';
    latencyResults.clear();
    codexResults.clear();
    for(const index of latencyBadges.keys())renderLatency(index);
    try{
      const phases=[
        {check:'tcp',label:'直连延迟',batch:24,results:latencyResults},
        {check:'codex',label:'Codex 可达性',batch:8,results:codexResults}
      ];
      const errors=[];
      for(const {check,label,batch,results} of phases){
        if(run!==latencyRun)return;
        note('cl-modal-status','正在测试'+label+'…');
        try{
          for(let start=0;start<routes.length;start+=batch){
            const indices=Array.from({length:Math.min(batch,routes.length-start)},(_,index)=>start+index);
            const reply=await api('proxy/subscription/latency',{indices,revision,check});
            if(run!==latencyRun)return;
            for(const item of reply.results){results.set(item.index,item);renderLatency(item.index);}
            note('cl-modal-status',label+' '+Math.min(start+batch,routes.length)+' / '+routes.length);
          }
        }catch(e){errors.push(label+'未完成：'+e.message);}
      }
      if(run!==latencyRun)return;
      const statuses=[...codexResults.values()];
      const denied=statuses.filter(result=>result.status==='denied').length;
      const unknown=routes.length-statuses.filter(result=>result.status!=='unknown').length;
      const summary=['测试完成',denied?denied+' 条不支持 Codex':'',unknown?unknown+' 条 Codex 状态未确认':'',...errors];
      note('cl-modal-status',summary.filter(Boolean).join(' · '),errors.length>0);
    }
    finally{if(run===latencyRun)cancelLatency();}
  };

  const selectedIndices=()=>Array.from(routeList.querySelectorAll('.cl-route-row[data-picked=true]'),row=>Number(row.dataset.index));
  function renderRoutes(focusIndex){
    const oldScroll=routeList.scrollTop;
    routeList.replaceChildren();
    latencyBadges.clear();
    const names=[...picked,...sub.routes.filter(name=>!picked.has(name))];
    const indexOf=new Map(sub.routes.map((name,index)=>[name,index]));
    for(const name of names){
      const index=indexOf.get(name), selected=picked.has(name);
      const row=document.createElement('div');
      row.className='cl-route-row';row.dataset.index=index;row.dataset.picked=String(selected);
      const choice=document.createElement('button');
      choice.type='button';choice.className='cl-route';
      const nameLabel=document.createElement('span'), badge=document.createElement('span');
      const metrics=document.createElement('span'), codexBadge=document.createElement('span');
      nameLabel.className='cl-route-name';nameLabel.textContent=name;
      badge.className='cl-route-latency';badge.id='cl-route-latency-'+index;
      codexBadge.className='cl-route-codex';codexBadge.id='cl-route-codex-'+index;
      metrics.className='cl-route-metrics';metrics.append(badge,codexBadge);
      latencyBadges.set(index,{badge,codexBadge});renderLatency(index);
      choice.append(nameLabel,metrics);
      choice.setAttribute('aria-label',name);choice.setAttribute('aria-pressed',String(selected));
      choice.setAttribute('aria-describedby',badge.id+' '+codexBadge.id);
      choice.onclick=()=>{
        if(working || drag)return;
        picked=new Set(selectedIndices().map(i=>sub.routes[i]));
        if(selected)picked.delete(name);else picked.add(name);
        renderRoutes(index);count();
      };
      row.append(choice);
      if(selected){
        const grip=document.createElement('button');
        grip.type='button';grip.className='cl-route-grip';grip.textContent='☰';
        grip.setAttribute('aria-label','调整 '+name+' 的优先级');grip.title='拖动或按上下方向键调整优先级';
        grip.onkeydown=e=>{
          if(working || !['ArrowUp','ArrowDown'].includes(e.key))return;
          e.preventDefault();
          const up=e.key==='ArrowUp', next=up?row.previousElementSibling:row.nextElementSibling;
          if(next?.dataset.picked!=='true')return;
          animateMove([row,next],()=>{if(up)next.before(row);else next.after(row);});
          grip.focus();row.scrollIntoView({block:'nearest'});
        };
        row.append(grip);
      }
      routeList.append(row);
    }
    routeList.scrollTop=oldScroll;
    if(focusIndex!=null)routeList.querySelector('[data-index="'+focusIndex+'"] .cl-route')?.focus({preventScroll:true});
  }
  const reducedMotion=window.matchMedia('(prefers-reduced-motion: reduce)');
  const rowAnimations=new WeakMap();
  function animateFrom(row,offset){
    rowAnimations.get(row)?.cancel();
    if(reducedMotion.matches || Math.abs(offset)<1)return;
    rowAnimations.set(row,row.animate([{transform:'translateY('+offset+'px)'},{transform:'none'}],
      {duration:170,easing:'cubic-bezier(.2,.75,.3,1)'}));
  }

  function animateMove(rows,move){
    if(reducedMotion.matches){move();return;}
    const tops=rows.map(row=>row.getBoundingClientRect().top);
    move();
    rows.forEach((row,index)=>{
      rowAnimations.get(row)?.cancel();
      animateFrom(row,tops[index]-row.getBoundingClientRect().top);
    });
  }

  let drag=null,frame=0;
  function moveDrag(){
    if(!drag)return;
    const {row,y}=drag, bounds=routeList.getBoundingClientRect();
    const scroll=y<bounds.top+26?-6:y>bounds.bottom-26?6:0;
    if(scroll)routeList.scrollTop+=scroll;
    const others=Array.from(routeList.querySelectorAll('[data-picked=true]')).filter(other=>other!==row);
    const origin=bounds.top+routeList.clientTop-routeList.scrollTop;
    const desiredTop=y-drag.anchor;
    const top=Math.max(bounds.top,Math.min(desiredTop,bounds.bottom-row.offsetHeight));
    const middle=desiredTop+row.offsetHeight/2;
    const before=others.find(other=>middle<origin+other.offsetTop+other.offsetHeight/2);
    if(before && before.previousElementSibling!==row)animateMove(others,()=>before.before(row));
    else if(!before && others.length && others.at(-1).nextElementSibling!==row)
      animateMove(others,()=>others.at(-1).after(row));
    row.style.transform='translateY('+(top-origin-row.offsetTop)+'px)';
    frame=requestAnimationFrame(moveDrag);
  }
  function endDrag(){
    if(!drag)return;
    cancelAnimationFrame(frame);
    const {row}=drag, top=row.getBoundingClientRect().top;
    row.classList.remove('cl-dragging');row.style.removeProperty('transform');
    animateFrom(row,top-row.getBoundingClientRect().top);
    drag=null;
  }
  routeList.onpointerdown=e=>{
    const grip=e.target.closest('.cl-route-grip');
    if(!grip || working || drag || e.button!==0)return;
    e.preventDefault();const row=grip.parentElement;
    rowAnimations.get(row)?.cancel();
    routeList.setPointerCapture(e.pointerId);row.classList.add('cl-dragging');
    drag={row,y:e.clientY,id:e.pointerId,anchor:e.clientY-row.getBoundingClientRect().top};
    frame=requestAnimationFrame(moveDrag);
  };
  routeList.onpointermove=e=>{if(drag?.id===e.pointerId)drag.y=e.clientY;};
  routeList.onpointerup=e=>{if(drag?.id===e.pointerId){drag.y=e.clientY;cancelAnimationFrame(frame);moveDrag();endDrag();}};
  routeList.onlostpointercapture=routeList.onpointercancel=e=>{if(drag?.id===e.pointerId)endDrag();};
  dialog.addEventListener('close',()=>{endDrag();cancelLatency();});

  function open(which){
    if(working || !adminView())return;
    mode=which;const routes=which==='routes';el('cl-url-box').hidden=routes;el('cl-routes-box').hidden=!routes;
    latencyButton.hidden=!routes;latencyResults.clear();codexResults.clear();
    el('cl-url').required=!routes;el('cl-url').value='';el('cl-save').disabled=false;note('cl-modal-status','');
    el('cl-dialog-title').textContent=routes?'路线选择':sub?.configured?'更改订阅':'添加订阅';
    if(routes){
      if(!sub)return;picked=new Set(sub.selected);renderRoutes();
      count();
    }
    dialog.showModal();if(!routes)el('cl-url').focus();
  }
  async function submit(action,body){
    if(working || !adminView())return;working=true;if(sub)summary(sub);
    let needsSelection=false;
    const modal=dialog.open;el('cl-save').disabled=true;el('cl-close').disabled=true;
    if(modal){cancelLatency();latencyButton.disabled=true;}
    const target=modal?'cl-modal-status':'cl-sub-status';note(target,action==='select'?'正在应用路线…':'正在下载并验证路线…');
    try{const next=await api('proxy/subscription/'+action,body);if(modal)dialog.close();summary(next);needsSelection=action==='save' && !next.selected.length;
      note('cl-sub-status',action==='select'?'路线选择已保存。':'订阅已更新。');}
    catch(e){note(target,e.message,true);}
    finally{working=false;el('cl-close').disabled=false;el('cl-save').disabled=false;latencyButton.disabled=false;if(sub)summary(sub);}
    if(needsSelection)open('routes');
  }
  el('cl-sub-edit').onclick=()=>open('url');el('cl-sub-pick').onclick=()=>open('routes');
  el('cl-sub-refresh').onclick=()=>submit('refresh',{});
  el('cl-close').onclick=()=>dialog.close();dialog.addEventListener('cancel',e=>{if(working)e.preventDefault();});
  el('cl-sub-form').onsubmit=e=>{e.preventDefault();if(mode==='routes')submit('select',{indices:selectedIndices(),revision:sub.revision});else submit('save',{url:el('cl-url').value.trim()});};
  window.clSubscriptionRefresh=readSub;
  sessionReady.then(()=>{if(activePanel==='network')readSub();});
  window.addEventListener('focus',()=>{if(!panel.hidden)check();});
  setInterval(()=>{if(!document.hidden && !panel.hidden && Date.now()-lastCheck>(stage==='waiting'||stage==='starting'?1800:20000))check();},2000);
})();

