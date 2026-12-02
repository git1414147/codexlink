'use strict';
(() => {
  const byId = id => document.getElementById(id);
  const panel = byId('codex-panel');
  const list = byId('codex-threads');
  const transcript = byId('codex-transcript');
  const messageRows = byId('codex-message-rows');
  const moreMessages = byId('codex-old-messages');
  const workspace = byId('codex-workspace');
  const model = byId('codex-model');
  const effort = byId('codex-effort');
  const message = byId('codex-message');
  const archived = byId('codex-archived');
  const dialog = byId('codex-question');
  const questions = new Map(), questionCards = new Map(), asyncAnswers = new Map();
  const interruptedTurns = new Map();
  const selectionKey = 'codexlink.selectedThread';
  const questionRecordKey = 'codexlink.questionRecords';
  let openQuestion = null, submittingQuestion = false, restoringQuestion = false;
  let ws, ready = false, serial = 0, active = null, running = null, busy = false;
  let waitingForMessage = false, threadResume = null, turnRevision = 0;
  let modelLoad, restoringModel = false;
  let projects = [], models = [], threads = [], threadCursor = null, turnCursor = null;
  let generation = 0, threadQuery = 0;
  let quotaLoading = false;
  let historyRetry = '', historyLoading = false, historyDetails = Promise.resolve();
  const historySections = new Map();
  let bots = [], selectedBinding = null, editingBot = null, savingBot = false;
  let sending = '', turnOutcome = null;
  let retryTimer, retryDelay = 1000;
  const pending = new Map(), rows = new Map();
  const attachButton = byId('codex-attach');
  const attachmentPicker = byId('codex-attachment-picker');
  const draftFileList = byId('codex-draft-files');
  const attachmentLimit = 8;
  let draftFiles = [], sendingDraft = false;

  function controls() {
    const send = byId('codex-send');
    send.disabled = !ready || waitingForMessage || busy || sendingDraft || !!active?.archived;
    if (attachButton) attachButton.disabled = waitingForMessage || busy || sendingDraft || !!active?.archived;
    for (const remove of draftFileList?.querySelectorAll('button') || []) remove.disabled = busy || sendingDraft;
    send.textContent = !ready ? '正在连接' : running ? '追加' : '发送';
    const status = byId('codex-composer-status');
    const text = !ready ? '正在连接 CodeX 中' : busy ? sending : waitingForMessage ? '正在加载对话' :
      running ? 'Codex 正在处理' : turnOutcome?.text || 'Codex 已连接';
    if (status.textContent !== text) status.textContent = text;
    status.title = turnOutcome?.text || sending;
    status.classList.toggle('error',ready && !busy && !running && !!turnOutcome?.error);
    if (!active) byId('codex-title').textContent = ready ? '新对话' : '正在连接 CodeX 中';
    model.disabled = effort.disabled = !!running;
    byId('codex-stop').disabled = !ready || !running;
    for (const button of list.querySelectorAll('.codex-thread-action')) {
      const deletingActive = button.dataset.action === 'delete' && button.dataset.thread === active?.id;
      button.disabled = !ready || busy || (deletingActive && !!running);
    }
    byId('codex-unarchive').hidden = !active?.archived;
    byId('codex-unarchive').disabled = !ready || busy;
    byId('codex-delete-project').disabled = !ready || !workspace.value || busy || !!running;
    byId('codex-new').disabled = !ready || busy;
    showMoreMessages();
    byId('codex-more').hidden = !threadCursor;
    byId('codex-open-question').hidden = !ready || !pendingQuestion(active?.id);
  }
  function showMoreMessages() {
    const nearTop = transcript.scrollTop <= (moreMessages.hidden ? 4 : moreMessages.offsetHeight + 8);
    moreMessages.hidden = !active || (!historyRetry && (!turnCursor || !nearTop));
    moreMessages.disabled = historyLoading;
    moreMessages.textContent = historyLoading ? '正在加载…' : historyRetry ? '重新加载消息' : '显示更多消息';
  }
  transcript.addEventListener('scroll', showMoreMessages, {passive:true});
  function localStatus(text, error = false) {
    if (!text || /^reconnecting\b|waiting for network/i.test(text)) return;
    turnOutcome = {text,error};
    controls();
  }
  function rpc(method, params = {}) {
    if (ws?.readyState !== WebSocket.OPEN) return Promise.reject(new Error('Codex 尚未连接'));
    const id = ++serial;
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        pending.delete(id);
        reject(new Error('Codex 请求超时'));
      }, 40000);
      pending.set(id, {resolve, reject, timer});
      ws.send(JSON.stringify({id, method, params}));
    });
  }
  const activityLabels = {
    plan:'计划', reasoning:'思考摘要', commandExecution:'执行命令', fileChange:'文件变更',
    mcpToolCall:'工具调用', dynamicToolCall:'工具调用', functionCallOutput:'工具结果',
    collabAgentToolCall:'子代理调用', subAgentActivity:'子代理活动', webSearch:'网页查询',
    imageView:'查看图片', imageGeneration:'生成图片', image:'图片附件', localImage:'图片附件',
    audio:'音频附件', localAudio:'音频附件', mention:'引用', skill:'技能', hookPrompt:'钩子提示',
    enteredReviewMode:'开始审查', exitedReviewMode:'审查结果', contextCompaction:'压缩上下文', sleep:'等待'
  };
  const qqOrigin = /^(?:<codexlink_qq_origin\/>|<codexlink_qq_origin>[^<]*<\/codexlink_qq_origin>|<codexlink_qq_delivery>[\s\S]*<\/codexlink_qq_delivery>)$/;
  const webAppend = '<codexlink_append/>';
  const qqAppend = '<codexlink_qq_origin>append</codexlink_qq_origin>';
  function userMessageTitle(item) {
    const text = (item.content || []).filter(part => part.type === 'text').map(part => part.text);
    const fromQQ = text.some(part => qqOrigin.test(part));
    const appended = text.includes(webAppend) || text.includes(qqAppend);
    return '你' + (fromQQ ? ' · QQ' : '') + (appended ? ' · 追加' : '');
  }
  function itemText(item, streamed) {
    switch (item.type) {
      case 'userMessage': return (item.content || []).filter(part => part.type === 'text' && part.text !== webAppend && !qqOrigin.test(part.text) && !/^<codexlink_computer_context>[\s\S]*<\/codexlink_computer_context>$/.test(part.text)).map(part =>
        part.text.replace(/<send_user_message_question_reply>\s*([\s\S]*?)\s*<\/send_user_message_question_reply>/g,(full,body)=>{
          try {
            const data = JSON.parse(body);
            return (Array.isArray(data) ? data : [data]).map(reply => reply.question + '：' + reply.answer).join('\n');
          } catch {return full;}
        })).join('\n');
      case 'agentMessage':
      case 'plan': return (item.text || '') + streamed;
      case 'reasoning': return (item.summary || []).join('\n') + streamed;
      case 'commandExecution': return [item.command, item.cwd && '目录 ' + item.cwd,
        item.exitCode != null && '退出码 ' + item.exitCode, ((item.aggregatedOutput || '') + streamed).slice(-3500)].filter(Boolean).join('\n');
      case 'fileChange': return [...(item.changes || []).map(change => [change.path || change.filePath, change.diff]
        .filter(Boolean).join('\n')), streamed].filter(Boolean).join('\n\n');
      case 'imageView': return item.path || '';
      default: {
        const {id, type, startedAtMs, completedAtMs, ...details} = item;
        const formatted = Object.keys(details).length && JSON.stringify(details,
          (_, value) => typeof value === 'string' && value.startsWith('data:') ? '（内嵌媒体）' : value, 2);
        return [formatted, streamed].filter(Boolean).join('\n\n');
      }
    }
  }
  function activityPreview(item, text) {
    const paths = item.changes || [];
    const firstPath = paths[0]?.path || paths[0]?.filePath;
    const file = firstPath && (firstPath + (paths.length > 1 ? ' 等 ' + paths.length + ' 项' : ''));
    return (item.command || file || item.query || item.path || item.savedPath ||
      [item.server || item.namespace, item.tool].filter(Boolean).join(' / ') || item.name ||
      (['plan','reasoning'].includes(item.type) ? text : '')).trim().replace(/\s+/g, ' ').slice(0, 180);
  }
  function rowFor(item) {
    if (rows.has(item.id)) return rows.get(item.id);
    const chat = item.type === 'userMessage' || item.type === 'agentMessage';
    const article = document.createElement(chat ? 'article' : 'details');
    article.className = 'codex-item ' + (chat ? item.type : 'codex-activity');
    const title = document.createElement('strong');
    const text = document.createElement('div');
    let preview, state;
    text.className = 'codex-item-text';
    if (chat) article.append(title, text);
    else {
      const summary = document.createElement('summary');
      preview = document.createElement('span');
      preview.className = 'codex-activity-preview';
      state = document.createElement('small');
      summary.append(title, preview, state);
      article.append(summary, text);
    }
    const row = {article, title, text, preview, state, item, streamed:''};
    rows.set(item.id, row);
    return row;
  }
  const publishedImages = '/api/codex/images/';
  const sharedImages = '/var/lib/codexlink-images/';
  const attachmentRoute = '/api/codex/attachments/';
  const attachmentDirectory = '/var/lib/codexlink-attachments/';

  function attachmentPath(path) {
    if (typeof path !== 'string' || !path.startsWith(attachmentDirectory)) return null;
    const key = path.slice(attachmentDirectory.length);
    const match = key.match(/^([a-f0-9]{32})\/([^\/\\\x00-\x1f\x7f]+)$/);
    if (!match || match[2] === '.' || match[2] === '..') return null;
    return {name:match[2],src:attachmentRoute + match[1] + '/' + encodeURIComponent(match[2])};
  }

  function attachmentThumbnail(src,title) {
    const button = document.createElement('button');
    button.type = 'button';
    button.className = 'codex-image-thumb';
    button.setAttribute('aria-label','查看原图：' + title);
    button.onclick = () => showImage(src,title);
    const image = document.createElement('img');
    image.loading = 'lazy';
    image.decoding = 'async';
    image.alt = title;
    image.src = src;
    button.append(image);
    return button;
  }
  function publishedImage(path) {
    if (typeof path !== 'string') return '';
    const src = path.replace(/^sandbox:/,'');
    const prefix = [publishedImages,sharedImages].find(root=>src.startsWith(root));
    if (!prefix) return '';
    try {
      const name = decodeURIComponent(src.slice(prefix.length));
      if (name.startsWith('.') || /[\\/\x00-\x1f\x7f]/.test(name) || !/\.(png|jpe?g|gif|webp)$/i.test(name)) return '';
      return publishedImages + encodeURIComponent(name);
    } catch {return '';}
  }
  function showImage(src, title) {
    const preview = byId('codex-image-preview');
    const image = byId('codex-preview-image');
    if (!preview || !image) return;
    photoPointers.clear();
    photoTap = true;
    photoScale = 1;
    photoX = photoY = 0;
    image.alt = title;
    image.src = src;
    if (!preview.open) preview.showModal();
    drawImagePreview();
  }
  function imageInMessage(row, value) {
    const images = [];
    if (row.item.type === 'agentMessage') {
      for (const match of value.matchAll(/!\[([^\]\r\n]*)\]\(\s*(?:<([^>\r\n]+)>|([^\s)]+))(?:\s+"[^"\r\n]*")?\s*\)/g)) {
        const src = publishedImage(match[2] || match[3]);
        if (src) images.push({src,title:match[1],index:match.index,length:match[0].length});
      }
    } else if (['imageView','imageGeneration','image','localImage'].includes(row.item.type)) {
      const src = publishedImage(row.item.savedPath || row.item.path || row.item.url);
      if (src) images.push({src,title:'图片',index:0,length:value.length});
    }
    if (!images.length) {
      row.text.textContent = value;
      row.inlineImages = [];
      return;
    }
    const fragment = document.createDocumentFragment();
    const previous = row.inlineImages || [];
    row.inlineImages = [];
    let end = 0;
    for (const {src,title:caption,index,length} of images) {
      fragment.append(document.createTextNode(value.slice(end,index)));
      const title = caption || '图片';
      const saved = previous[row.inlineImages.length];
      let button = saved?.src === src && saved.title === title ? saved.button : null;
      if (!button) button = attachmentThumbnail(src,title);
      fragment.append(button);
      row.inlineImages.push({src,title,button});
      end = index + length;
    }
    fragment.append(document.createTextNode(value.slice(end)));
    row.text.replaceChildren(fragment);
    if (row.preview && !row.imageOpened) {
      row.article.open = true;
      row.imageOpened = true;
    }
  }

  const photoPreview = byId('codex-image-preview');
  const photoImage = byId('codex-preview-image');
  const photoPointers = new Map();
  let photoScale = 1, photoX = 0, photoY = 0, photoTap = true;

  function drawImagePreview() {
    if (!photoPreview.open) return;
    const maxX = Math.max(0,(photoImage.offsetWidth * photoScale - photoPreview.clientWidth)/2);
    const maxY = Math.max(0,(photoImage.offsetHeight * photoScale - photoPreview.clientHeight)/2);
    photoX = Math.max(-maxX,Math.min(maxX,photoX));
    photoY = Math.max(-maxY,Math.min(maxY,photoY));
    photoImage.style.transform = 'translate(-50%,-50%) translate(' + photoX + 'px,' + photoY + 'px) scale(' + photoScale + ')';
  }
  function zoomPreview(nextScale, from, to) {
    const scale = Math.max(1,Math.min(8,nextScale));
    const ratio = scale / photoScale;
    const centerX = photoPreview.clientWidth / 2, centerY = photoPreview.clientHeight / 2;
    photoX = to.x - centerX - (from.x - centerX - photoX) * ratio;
    photoY = to.y - centerY - (from.y - centerY - photoY) * ratio;
    photoScale = scale;
    drawImagePreview();
  }
  const photoPoint = event => ({x:event.clientX,y:event.clientY});
  const photoDistance = (a,b) => Math.hypot(a.x-b.x,a.y-b.y);
  const photoMid = (a,b) => ({x:(a.x+b.x)/2,y:(a.y+b.y)/2});
  if (photoPreview && photoImage) {
    photoPreview.addEventListener('pointerdown',event=>{
      if (event.pointerType === 'mouse' && event.button !== 0) return;
      photoTap = !photoPointers.size;
      const point = photoPoint(event);
      photoPointers.set(event.pointerId,{point,start:point});
      photoPreview.setPointerCapture(event.pointerId);
    });
    photoPreview.addEventListener('pointermove',event=>{
      const pointer = photoPointers.get(event.pointerId);
      if (!pointer) return;
      const before = pointer.point;
      const after = photoPoint(event);
      pointer.point = after;
      if (photoDistance(pointer.start,after) > 8) photoTap = false;
      const other = [...photoPointers].find(([id])=>id !== event.pointerId)?.[1].point;
      if (other) {
        const original = photoDistance(before,other);
        if (original > 0) zoomPreview(photoScale*photoDistance(after,other)/original,
          photoMid(before,other),photoMid(after,other));
      } else if (!photoTap) {
        photoX += after.x - before.x;
        photoY += after.y - before.y;
        drawImagePreview();
      }
    });
    function endPreviewPointer(event) {
      const pointer = photoPointers.get(event.pointerId);
      if (!pointer) return;
      photoPointers.delete(event.pointerId);
      if (event.type === 'pointercancel' || photoDistance(pointer.start,photoPoint(event)) > 8) photoTap = false;
    }
    photoPreview.addEventListener('pointerup',endPreviewPointer);
    photoPreview.addEventListener('pointercancel',endPreviewPointer);
    photoPreview.addEventListener('click',event=>{
      if (!photoTap || photoPointers.size || !photoPreview.open) return;
      event.preventDefault();
      event.stopPropagation();
      photoPreview.close();
    });
    photoPreview.addEventListener('wheel',event=>{
      event.preventDefault();
      photoTap = false;
      const point = photoPoint(event);
      zoomPreview(photoScale * Math.exp(-event.deltaY*0.002),point,point);
    },{passive:false});
    photoPreview.addEventListener('contextmenu',event=>event.preventDefault());
    photoPreview.addEventListener('close',()=>{
      if (!photoPreview.open) photoPointers.clear();
    });
    photoImage.addEventListener('load',drawImagePreview);
    window.addEventListener('resize',drawImagePreview);
  }

  function renderItem(row, container) {
    const {item} = row;
    let value = itemText(item, row.streamed);
    const attachments = [];
    if (item.type === 'userMessage') {
      value = value.replace(/<codexlink_file>([^\r\n]*?)<\/codexlink_file>/g,(full,body)=>{
        try {
          const file = attachmentPath(JSON.parse(body));
          if (!file) return full;
          attachments.push({type:'file',...file});
          return '';
        } catch {return full;}
      });
      for (const part of item.content || []) {
        const image = part.type === 'localImage' && attachmentPath(part.path);
        if (image) attachments.push({type:'image',...image});
      }
      if (attachments.length) value = value.trimEnd();
    }
    if (item.type === 'reasoning' && !value.trim()) return;
    if (row.preview) {
      row.title.textContent = activityLabels[item.type] || '活动记录';
      row.preview.textContent = activityPreview(item, value);
      row.state.textContent = ({inProgress:'进行中', completed:'已完成', failed:'失败', declined:'已拒绝',
        interrupted:'已停止', cancelled:'已取消'})[item.status] || '';
    } else {
      if (!value && !attachments.length) return;
      if (item.type === 'userMessage') row.title.textContent = userMessageTitle(item);
      else row.title.textContent = item.phase === 'commentary' ? 'Codex · 进度' : 'Codex';
    }
    imageInMessage(row,value || (attachments.length ? '' : '暂无详情'));
    for (const {type,name,src} of attachments) {
      if (type === 'image') row.text.append(attachmentThumbnail(src,name));
      else {
        const file = document.createElement(adminView() ? 'a' : 'span');
        file.className = 'codex-item-file';
        file.textContent = file.title = name;
        if (adminView()) {file.href = src; file.download = name;}
        row.text.append(file);
      }
    }
    if (!row.article.parentNode) container.append(row.article);
    if (!row.preview) waitingForMessage = false;
  }
  function putItem(item, container = messageRows) {
    if (item.lazyTurn) {
      if (rows.has(item.id)) return;
      const row = rowFor(item);
      const threadId = active.id, stamp = generation;
      row.title.textContent = activityLabels[item.type] || '工具调用';
      row.preview.textContent = activityPreview(item,'');
      container.append(row.article);
      let loading = false;
      row.article.ontoggle = async () => {
        if (!row.article.open || loading || stamp !== generation) return;
        loading = true;
        row.text.textContent = '正在加载…';
        try {
          const result = await rpc('thread/items/read',{threadId,turnId:item.lazyTurn,itemIds:[item.id]});
          if (stamp !== generation || !row.article.ontoggle) return;
          const full = result.data.find(entry=>entry.item.id === item.id)?.item;
          if (!full) throw new Error('未找到这条工具记录');
          row.article.ontoggle = null;
          row.item = full;
          renderItem(row,container);
        } catch(err) {row.text.textContent = err.message + '，收起后可重新展开。';}
        finally {loading = false;}
      };
      return;
    }
    const row = rowFor(item);
    if (row.item.lazyTurn) {row.article.ontoggle = null; delete row.item.lazyTurn;}
    if (item.text || item.summary?.length || item.aggregatedOutput) row.streamed = '';
    row.item = {...row.item, ...item};
    renderItem(row, container);
    if (item.type === 'userMessage') {
      (item.content || []).forEach((part,index) => {
        if (part.type !== 'text' && !(part.type === 'localImage' && attachmentPath(part.path)))
          putItem({...part, id:item.id + '/attachment/' + index}, container);
      });
    }
  }
  function appendDelta(params, kind) {
    if (!params.delta) return;
    const row = rowFor({id:params.itemId, type:kind});
    row.streamed += params.delta;
    if (kind === 'commandExecution' && row.streamed.length > 4000) row.streamed = row.streamed.slice(-3500);
    renderItem(row, messageRows);
  }
  function questionList(threadId) {
    return questions.get(threadId) || [];
  }
  function pendingQuestion(threadId) {
    const list = questionList(threadId).filter(q => q.state === 'pending' && (q.structured || questionCards.has(q.key)));
    return list.find(q => q.structured) || list.at(-1);
  }
  function asyncKey(itemId, index) {
    return JSON.stringify(['request_user_input_async',itemId,index]);
  }
  function replyLabel(label) {
    const encoder = new TextEncoder();
    let length = 0, result = '';
    for (const char of label || '') {
      length += encoder.encode(char).length;
      if (length > 512) break;
      result += char === '\n' || char === '\r' ? ' ' : char;
    }
    return result;
  }
  function replyKeys(item) {
    if (item.type !== 'userMessage') return [];
    const keys = [];
    for (const part of item.content || []) {
      if (part.type !== 'text') continue;
      const replies = part.text.matchAll(/<send_user_message_question_reply>\s*([\s\S]*?)\s*<\/send_user_message_question_reply>/g);
      for (const [,body] of replies) {
        try {
          const data = JSON.parse(body);
          for (const reply of Array.isArray(data) ? data : [data])
            if (typeof reply?.questionItemId === 'string' && typeof reply.answer === 'string' && reply.answer.trim()) {
              const identity = JSON.parse(reply.questionItemId);
              if (Array.isArray(identity) && identity.length === 3 && identity[0] === 'request_user_input_async')
                keys.push(JSON.stringify(identity));
            }
        } catch {}
      }
    }
    return keys;
  }
  function observeAnswers(threadId, item) {
    const keys = replyKeys(item);
    if (!keys.length) return;
    if (!asyncAnswers.has(threadId)) asyncAnswers.set(threadId,new Set());
    const answers = asyncAnswers.get(threadId);
    for (const key of keys) answers.add(key);
    for (const q of questionList(threadId)) {
      if (!q.structured && q.parts.every(part => answers.has(part.id))) resolveQuestion(q,'answered');
    }
  }
  function saveQuestion(q) {
    if (!questions.has(q.threadId)) questions.set(q.threadId,[]);
    questions.get(q.threadId).push(q);
    return q;
  }
  function turnInterrupted(threadId, turnId) {
    return interruptedTurns.get(threadId)?.has(turnId);
  }
  function settleInterruptedQuestions(threadId, turnId) {
    if (!threadId || !turnId) return;
    if (!interruptedTurns.has(threadId)) interruptedTurns.set(threadId,new Set());
    interruptedTurns.get(threadId).add(turnId);
    for (const q of questionList(threadId))
      if (q.turnId === turnId) resolveQuestion(q,'stopped');
  }
  function recoverAsyncQuestion(threadId, item, turnId) {
    if (item.type !== 'agentMessage' || !item.questions?.length) return null;
    const key = 'async:' + item.id;
    const existing = questionList(threadId).find(q => q.key === key);
    if (existing) {
      if (!existing.turnId) existing.turnId = turnId;
      if (turnInterrupted(threadId,existing.turnId)) resolveQuestion(existing,'stopped');
      return existing;
    }
    const parts = item.questions.map((q,i) => ({
      id:asyncKey(item.id,i),question:q.title,isOther:true,options:(q.options || []).map(label=>({label}))
    }));
    const answered = parts.every(part => asyncAnswers.get(threadId)?.has(part.id));
    const state = answered ? 'answered' : turnInterrupted(threadId,turnId) ? 'stopped' : 'pending';
    return saveQuestion({key,threadId,turnId,itemId:item.id,parts,structured:false,state});
  }
  function renderQuestion(q) {
    if (q.threadId !== active?.id) return;
    let card = questionCards.get(q.key);
    if (!card) {
      const source = rows.get(q.itemId)?.article;
      if (!q.structured && !source?.parentNode) return;
      card = document.createElement('div');
      card.className = 'codex-item codex-question-record';
      const label = document.createElement('strong');
      label.textContent = 'Codex 提问';
      const status = document.createElement('small');
      const content = document.createElement('div');
      content.className = 'codex-item-text';
      content.textContent = q.parts.map(part=>part.question || part.header || '请输入答案').join('\n');
      const answer = document.createElement('button');
      answer.type = 'button';
      answer.textContent = '回答';
      answer.onclick = () => showQuestion(q);
      card.append(label,status,content,answer);
      if (source?.parentNode) source.after(card);
      else messageRows.append(card);
      questionCards.set(q.key,card);
    }
    card.children[1].textContent = ({pending:'未回答',answered:'已回答',stopped:'已停止',closed:'已处理',disconnected:'等待同步'})[q.state];
    card.children[3].hidden = !ready || q.state !== 'pending';
  }
  function resolveQuestion(q, state) {
    if (q.state === state || q.state === 'answered' || (q.state === 'stopped' && state !== 'answered')) return;
    q.state = state;
    persistQuestion(q);
    renderQuestion(q);
    if (openQuestion === q && dialog.open && (state === 'stopped' || !submittingQuestion)) dialog.close();
  }
  function storedQuestions() {
    try {
      const records = JSON.parse(localStorage.getItem(questionRecordKey) || '[]');
      return Array.isArray(records) ? records : [];
    } catch {return [];}
  }
  function persistQuestion(q) {
    if (!q.structured || !adminView()) return;
    const records = storedQuestions().filter(entry=>entry.threadId !== q.threadId || entry.key !== q.key);
    const parts = q.parts.map(part=>({question:replyLabel(part.question || part.header)}));
    records.push({threadId:q.threadId,key:q.key,itemId:q.itemId,turnId:q.turnId,parts,state:q.state});
    try {localStorage.setItem(questionRecordKey,JSON.stringify(records.slice(-64)));} catch {}
  }
  function restoreQuestionRecords(threadId) {
    if (!adminView()) return;
    const known = new Set(questionList(threadId).map(q=>q.key));
    for (const record of storedQuestions()) {
      if (record.threadId === threadId && Array.isArray(record.parts) && !known.has(record.key))
        saveQuestion({...record,structured:true,state:['answered','stopped','closed'].includes(record.state)?record.state:'disconnected'});
    }
  }
  function selection(id) {
    try {
      if (id === undefined) return sessionStorage.getItem(selectionKey);
      if (id) sessionStorage.setItem(selectionKey,id);
      else sessionStorage.removeItem(selectionKey);
    } catch {}
    return null;
  }
  function event(packet) {
    const p = packet.params || {};
    const m = packet.method;
    if (m === 'turn/completed' && p.turn?.status === 'interrupted')
      settleInterruptedQuestions(p.threadId,p.turn.id);
    if (m === 'item/tool/requestUserInput' && Object.hasOwn(packet,'id')) {
      if (!adminView() || !p.threadId || !p.questions?.length) return;
      const key = 'blocking:' + (p.itemId || String(packet.id));
      let q = questionList(p.threadId).find(entry => entry.key === key);
      if (!q) q = saveQuestion({key,threadId:p.threadId,turnId:p.turnId,itemId:p.itemId,
        parts:p.questions,structured:true,state:'pending'});
      if (!['answered','stopped'].includes(q.state) && (q.state !== 'closed' || !q.resolved || q.requestId !== packet.id)) q.state = 'pending';
      q.requestId = packet.id;
      q.turnId = p.turnId || q.turnId;
      q.parts = p.questions;
      if (turnInterrupted(p.threadId,q.turnId) && q.state !== 'answered') q.state = 'stopped';
      persistQuestion(q);
      renderQuestion(q);
      if (q.state === 'pending' && p.threadId === active?.id && !panel.hidden) showQuestion();
      controls();
      return;
    }
    if (Object.hasOwn(packet,'id') && pending.has(packet.id)) {
      const call = pending.get(packet.id);
      pending.delete(packet.id);
      clearTimeout(call.timer);
      if (packet.error) call.reject(new Error(packet.error.message || '操作失败'));
      else call.resolve(packet.result);
      return;
    }
    if (m === 'serverRequest/resolved') {
      const q = questionList(p.threadId).find(q => q.structured && q.requestId === p.requestId);
      if (q) {q.resolved = true; resolveQuestion(q,'closed');}
      controls();
      return;
    }
    if (m === 'codexlink/error') {
      ws?.close();
      return;
    }
    if (m === 'codexlink/notice') {
      localStatus(p.message, true);
      return;
    }
    if (m === 'project/changed') loadProjects().catch(() => {});
    if (['thread/deleted','thread/archived','thread/unarchived','thread/name/updated'].includes(m)) {
      if (m === 'thread/deleted') {
        if (active?.id === p.threadId) newDraft();
        loadBots().catch(() => {});
      }
      if (active?.id === p.threadId && m === 'thread/name/updated') {
        active.name = p.threadName || '';
        byId('codex-title').textContent = active.name || active.preview || '未命名对话';
      }
      loadThreads().catch(() => {});
    }
    if (!active || p.threadId !== active.id) return;
    const scroll = transcript.scrollHeight - transcript.scrollTop - transcript.clientHeight < 120;
    switch (m) {
      case 'turn/started':
        turnRevision++;
        running = p.turn.id;
        active.status = {type:'active'};
        turnOutcome = null;
        break;
      case 'item/started':
      case 'item/completed':
        if (p.item) {
          observeAnswers(p.threadId,p.item);
          putItem(p.item);
        }
        if (m === 'item/completed' && p.item) {
          const q = recoverAsyncQuestion(p.threadId,p.item,p.turnId || running);
          if (q) {
            renderQuestion(q);
            if (q.state === 'pending' && !panel.hidden && !restoringQuestion) showQuestion();
          }
        }
        break;
      case 'item/agentMessage/delta': appendDelta(p, 'agentMessage'); break;
      case 'item/plan/delta': appendDelta(p, 'plan'); break;
      case 'item/reasoning/summaryTextDelta': appendDelta(p, 'reasoning'); break;
      case 'item/commandExecution/outputDelta': appendDelta(p, 'commandExecution'); break;
      case 'item/fileChange/outputDelta': appendDelta(p, 'fileChange'); break;
      case 'item/fileChange/patchUpdated': putItem({id:p.itemId, type:'fileChange', changes:p.changes}); break;
      case 'item/mcpToolCall/progress':
        if (p.message) appendDelta({itemId:p.itemId, delta:p.message + '\n'}, 'mcpToolCall');
        break;
      case 'turn/completed':
        if (!running || running === p.turn.id) {
          turnRevision++;
          running = null;
          active.status = {type:'idle'};
          turnOutcome = {text:({completed:'已完成',interrupted:'已停止',failed:'本轮对话失败'})[p.turn.status] || '本轮已结束'};
        }
        for (const item of p.turn.items || []) observeAnswers(p.threadId,item);
        for (const item of p.turn.items || []) {
          putItem(item);
          const q = recoverAsyncQuestion(p.threadId,item,p.turn.id);
          if (q) renderQuestion(q);
        }
        for (const q of questionList(p.threadId))
          if (q.structured && q.turnId === p.turn.id && q.state === 'pending') resolveQuestion(q,'closed');
        if (p.turn.status !== 'interrupted' && !panel.hidden && !restoringQuestion &&
            (p.turn.items || []).some(item => item.questions?.length))
          showQuestion();
        if (p.turn.status === 'failed') localStatus(p.turn.error?.message || '本轮对话失败', true);
        loadThreads().catch(() => {});
        break;
      case 'error':
        localStatus(p.error?.message || 'Codex 请求出错', true);
        break;
    }
    if (scroll) transcript.scrollTop = transcript.scrollHeight;
    controls();
  }
  async function refreshQuota() {
    if (!ready || panel.hidden || document.hidden || quotaLoading) return;
    quotaLoading=true;
    const node=byId('codex-quota');
    try {
      const data=await rpc('account/rateLimits/read');
      const limits=data.rateLimitsByLimitId?.codex || data.rateLimits || {};
      const weekly=[limits.primary,limits.secondary].find(w=>w?.windowDurationMins===10080 && Number.isFinite(w.usedPercent));
      node.textContent=weekly
        ? '7 天剩余 '+Math.max(0,100-weekly.usedPercent).toFixed(1).replace(/\.0$/,'')+'%'
        : '7 天额度 · 暂无数据';
      node.title=weekly?.resetsAt?'重置时间 '+new Date(weekly.resetsAt*1000).toLocaleString():'';
    } catch {
      node.textContent='7 天额度 · 暂时无法读取';
      node.title='';
    } finally {quotaLoading=false;}
  }
  setInterval(refreshQuota,10000);
  document.addEventListener('visibilitychange',refreshQuota);
  async function loadModels() {
    const all = [];
    let cursor;
    do {
      const page = await rpc('model/list',{cursor,limit:30});
      all.push(...page.data);
      cursor = page.nextCursor;
    } while (cursor);
    models = all;
    const current = model.value;
    model.replaceChildren(...models.map(m => new Option(m.displayName || m.model,m.model)));
    model.value = models.some(m => m.model === current) ? current : models.find(m => m.isDefault)?.model || models[0]?.model || '';
    loadEffort();
  }
  function loadEffort(preferred) {
    const selected = models.find(m => m.model === model.value);
    const names = {none:'无',minimal:'最低',low:'低',medium:'中',high:'高',xhigh:'很高',max:'最高',ultra:'Ultra'};
    const choices = (selected?.supportedReasoningEfforts || []).map(v => v.reasoningEffort);
    effort.replaceChildren(...choices.map(v => new Option(names[v] || v,v)));
    effort.value = choices.includes(preferred) ? preferred : selected?.defaultReasoningEffort || choices[0] || '';
  }
  async function loadProjects() {
    const all = [];
    let cursor;
    do {
      const page = await rpc('project/list',{cursor,limit:50});
      all.push(...page.data);
      cursor = page.nextCursor;
    } while (cursor);
    const chosen = workspace.value;
    projects = all;
    workspace.replaceChildren(new Option('全部工作区',''),...projects.map(p => new Option(p.name,p.id)));
    if (projects.some(p => p.id === chosen)) workspace.value = chosen;
    controls();
  }
  function threadAction(thread, action, label, job) {
    const button = document.createElement('button');
    button.type = 'button';
    button.className = 'codex-thread-action';
    button.dataset.action = action;
    button.dataset.thread = thread.id;
    button.setAttribute('data-admin','');
    button.textContent = label;
    button.setAttribute('aria-label', label + '：' + (thread.name || thread.preview || '未命名对话'));
    button.onclick = () => job(thread).catch(showError);
    return button;
  }
  function renderThreads() {
    list.replaceChildren();
    for (const thread of threads) {
      const row = document.createElement('div');
      row.className = 'codex-thread';
      const button = document.createElement('button');
      button.type = 'button';
      button.className = 'codex-thread-title';
      button.textContent = thread.name || thread.preview || '未命名对话';
      button.title = thread.cwd || '';
      button.setAttribute('aria-pressed',String(thread.id === active?.id));
      button.onclick = () => selectThread({...thread, archived:archived.checked}).catch(showError);
      const bound = bots.find(bot => bot.threadId === thread.id);
      const bind = threadAction(thread, 'bind', bound?.name || '绑定', th => bindBot(th, bound));
      if (bound) bind.removeAttribute('data-admin');
      bind.title = bound ? '机器人设置 · ' + bound.name : '绑定 QQ 机器人';
      bind.setAttribute('aria-haspopup','dialog');
      row.append(button,threadAction(thread,'rename','改名',renameThread),
        threadAction(thread,'delete','删除',deleteThread),bind);
      list.append(row);
    }
    if (!threads.length) list.textContent = '暂无对话';
  }
  async function loadBots() {
    const data = await api('qq/bots');
    const next = data.bots || [];
    const changed = JSON.stringify(bots.map(b => [b.id,b.threadId,b.name])) !==
      JSON.stringify(next.map(b => [b.id,b.threadId,b.name]));
    bots = next;
    if (changed) { renderThreads(); controls(); }
    if (byId('qq-bots-dialog').open) renderBots();
  }
  function qqButton(label, action) {
    const button = document.createElement('button');
    button.type = 'button';
    button.textContent = label;
    button.setAttribute('data-admin','');
    button.onclick = action;
    return button;
  }
  function renderBots() {
    const list = byId('qq-bots-list');
    list.replaceChildren();
    if (!bots.length) list.textContent = '暂无 QQ 机器人';
    for (const bot of bots) {
      const row = document.createElement('div');
      row.className = 'qq-bot-entry';
      const title = document.createElement('strong');
      title.textContent = bot.name || 'QQ 机器人';
      const meta = document.createElement('div');
      meta.textContent = 'ID ' + bot.id + ' · ' + (bot.status || '等待连接');
      row.append(title,meta);
      list.append(row);
      const buttons = document.createElement('div');
      buttons.className = 'actions';
      buttons.append(qqButton('对话', async event => {
        const button=event.currentTarget;
        button.disabled=true;
        try {
          const {url}=await api('qq/bots/chat',{id:bot.id});
          location.assign(url);
        } catch(err) {
          byId('qq-bots-feedback').textContent=err.message;
        } finally {button.disabled=false;}
      }));
      buttons.append(qqButton(bot.paired ? '重新配对' : '配对', async () => {
        if (bot.paired && !await window.siteConfirm('重新配对', '重新授权能使用这个机器人的 QQ 私聊账号？')) return;
        try {
          const {code} = await api('qq/bots/pair',{id:bot.id});
          byId('qq-bots-feedback').textContent = '在 QQ 私聊直接发送配对码 ' + code + '，10 分钟内有效。';
        } catch (err) { byId('qq-bots-feedback').textContent = err.message; }
      }), qqButton('删除', async () => {
        if (!await window.siteConfirm('删除机器人','删除「' + (bot.name || bot.id) + '」及它的绑定？')) return;
        try { await api('qq/bots/delete',{id:bot.id}); await loadBots(); }
        catch (err) { byId('qq-bots-feedback').textContent = err.message; }
      }));
      row.append(buttons);
    }
  }
  const botSettingsDialog = byId('qq-settings-dialog');
  const botSettingsForm = byId('qq-settings-form');
  const botModel = byId('qq-settings-model');
  const botEffort = byId('qq-settings-effort');
  function fillBotEffort(selected = '') {
    const choice = models.find(entry=>entry.model === botModel.value);
    const labels = {none:'无',minimal:'最低',low:'低',medium:'中',high:'高',xhigh:'很高',max:'最高',ultra:'Ultra'};
    const efforts = (choice?.supportedReasoningEfforts || []).map(entry=>entry.reasoningEffort);
    botEffort.replaceChildren(new Option('跟随模型',''),...efforts.map(id=>new Option(labels[id] || id,id)));
    botEffort.disabled = !efforts.length;
    if (efforts.includes(selected)) botEffort.value = selected;
  }
  function openBotSettings(thread, bot) {
    if (botSettingsDialog.open) return;
    const readOnly = !adminView();
    editingBot = {id:bot.id,threadId:thread.id,name:bot.name};
    byId('qq-settings-title').textContent = bot.name || 'QQ 机器人';
    byId('qq-settings-thread').textContent = thread.name || thread.preview || '未命名对话';
    byId('qq-settings-feedback').textContent = '';
    botModel.replaceChildren(new Option('沿用会话模型',''),
      ...models.map(entry=>new Option(entry.displayName || entry.model,entry.model)));
    if (bot.model && !models.some(entry=>entry.model === bot.model)) {
      botModel.add(new Option(bot.model + '（当前不可用）',bot.model));
      byId('qq-settings-feedback').textContent = readOnly ? '当前模型不在可用列表里。' : '当前模型不在可用列表里，可以重新选择。';
    }
    botModel.value = bot.model || '';
    fillBotEffort(bot.effort);
    if (readOnly && bot.effort && !botEffort.value) {
      botEffort.add(new Option(bot.effort,bot.effort));
      botEffort.value = bot.effort;
    }
    botSettingsForm.elements.namedItem('qq-permission').value = bot.permission || 'allow';
    botModel.disabled = readOnly;
    botEffort.disabled = readOnly || botEffort.disabled;
    for (const input of botSettingsForm.querySelectorAll('input[type=radio]')) input.disabled = readOnly;
    byId('qq-settings-save').disabled = readOnly;
    byId('qq-settings-unbind').disabled = readOnly;
    byId('qq-settings-close').textContent = readOnly ? '关闭' : '取消';
    botSettingsDialog.showModal();
  }
  async function updateBotSettings(path, payload) {
    if (!adminView() || !editingBot || savingBot) return;
    savingBot = true;
    const buttons = ['qq-settings-save','qq-settings-unbind','qq-settings-close'].map(byId);
    for (const button of buttons) button.disabled = true;
    byId('qq-settings-feedback').textContent = '';
    try {
      await api(path,payload);
      botSettingsDialog.close();
      await loadBots();
    } catch(err) {
      if (botSettingsDialog.open) byId('qq-settings-feedback').textContent = err.message;
      else showError(err);
    } finally {
      savingBot = false;
      for (const button of buttons) button.disabled = false;
    }
  }
  botModel.onchange = () => fillBotEffort();
  botSettingsForm.onsubmit = event => {
    event.preventDefault();
    if (!adminView() || !editingBot) return;
    const permission = botSettingsForm.elements.namedItem('qq-permission').value;
    return updateBotSettings('qq/bots/settings',{id:editingBot.id,threadId:editingBot.threadId,
      model:botModel.value,effort:botEffort.value,permission});
  };
  byId('qq-settings-unbind').onclick = async () => {
    const bot = editingBot;
    if (!adminView() || !bot || !await window.siteConfirm('解除绑定','是否与机器人「' + bot.name + '」解除绑定？')) return;
    await updateBotSettings('qq/bots/bind',{id:bot.id,threadId:'',fromThreadId:bot.threadId});
  };
  byId('qq-settings-close').onclick = () => {if (!savingBot) botSettingsDialog.close();};
  botSettingsDialog.addEventListener('cancel',event=>{if (savingBot) event.preventDefault();});
  async function bindBot(thread, current) {
    if (current) {
      const bot = bots.find(entry=>entry.id === current.id && entry.threadId === thread.id);
      if (bot) openBotSettings(thread,bot);
      return;
    }
    if (!adminView()) return;
    if (archived.checked) throw new Error('请先取消归档再绑定机器人');
    await loadBots();
    selectedBinding = thread.id;
    const box = byId('qq-bind-list');
    box.replaceChildren();
    byId('qq-bind-feedback').textContent = '';
    if (!bots.length) box.textContent = '请先在「QQ 机器人」里添加。';
    for (const bot of bots) {
      const button = qqButton(bot.name + (bot.threadId ? ' · 已绑定其他对话' : ''), async () => {
        try {
          await api('qq/bots/bind',{id:bot.id,threadId:selectedBinding});
          byId('qq-bind-dialog').close();
          await loadBots();
        } catch (err) { byId('qq-bind-feedback').textContent = err.message; }
      });
      box.append(button);
    }
    byId('qq-bind-dialog').showModal();
  }
  byId('qq-bots-open').onclick = () => {
    byId('qq-bots-feedback').textContent = '';
    byId('qq-bots-form').reset();
    byId('qq-bots-form').hidden = true;
    renderBots();
    byId('qq-bots-dialog').showModal();
    loadBots().catch(err => {byId('qq-bots-feedback').textContent = err.message;});
  };
  byId('qq-bots-close').onclick = () => byId('qq-bots-dialog').close();
  byId('qq-bind-close').onclick = () => byId('qq-bind-dialog').close();
  byId('qq-bots-add').onclick = () => {
    byId('qq-bots-form').hidden = false;
    byId('qq-bot-id').focus();
  };
  byId('qq-bots-form').onsubmit = async event => {
    event.preventDefault();
    const save = byId('qq-bots-save');
    save.disabled = true;
    try {
      await api('qq/bots/add',{id:byId('qq-bot-id').value.trim(),key:byId('qq-bot-key').value.trim()});
      byId('qq-bots-form').reset();
      byId('qq-bots-form').hidden = true;
      byId('qq-bots-feedback').textContent = '已添加。需要在 QQ 私聊使用配对码后才能转发消息。';
      await loadBots();
    } catch (err) { byId('qq-bots-feedback').textContent = err.message; }
    finally { save.disabled = false; }
  };
  setInterval(() => { if (siteRole && !panel.hidden && !document.hidden) loadBots().catch(() => {}); }, 10000);
  async function loadThreads(append = false) {
    const query = ++threadQuery;
    const params = {limit:30,sortKey:'updated_at', archived:archived.checked,
      projectId:workspace.value || undefined,cursor:append ? threadCursor : undefined};
    let page = await rpc('thread/list',{...params,useStateDbOnly:true});
    if (!append && !page.data.length && !threads.length && !archived.checked && !workspace.value)
      page = await rpc('thread/list',params);
    if (query !== threadQuery) return;
    threadCursor = page.nextCursor;
    threads = append ? [...threads, ...page.data.filter(t=>!threads.some(old=>old.id===t.id))] : page.data;
    renderThreads();
    controls();
  }
  function newDraft(clearSelection = true) {
    if (clearSelection) selection(null);
    generation++;
    active = null;
    turnOutcome = null;
    busy = false;
    waitingForMessage = false;
    threadResume = null;
    restoringModel = false;
    running = null;
    if (dialog.open) dialog.close();
    turnCursor = null;
    historyRetry = '';
    historyLoading = false;
    historyDetails = Promise.resolve();
    restoringQuestion = false;
    rows.clear();
    historySections.clear();
    questionCards.clear();
    messageRows.replaceChildren();
    renderThreads();
    controls();
  }
  function renderHistoryTurn(threadId, turn, items, section, orderRecords = false) {
    for (const item of items) observeAnswers(threadId,item);
    const ordered = [];
    for (const item of items) {
      const live = rows.get(item.id)?.article.parentNode === messageRows;
      if (!live) putItem(item,section);
      const row = rows.get(item.id)?.article;
      if (row?.parentNode === section) ordered.push(row);
      const question = recoverAsyncQuestion(threadId,item,turn.id);
      if (question) {
        renderQuestion(question);
        const card = questionCards.get(question.key);
        if (card?.parentNode === section) ordered.push(card);
      }
      if (item.type === 'userMessage') {
        (item.content || []).forEach((_,index) => {
          const attachment = rows.get(item.id + '/attachment/' + index)?.article;
          if (attachment?.parentNode === section) ordered.push(attachment);
        });
      }
    }
    if (orderRecords) section.append(...ordered);
  }
  function restoreActiveTurn(turn, revision) {
    if (revision === turnRevision)
      running = active?.status?.type === 'active' && turn?.status === 'inProgress' ? turn.id : null;
  }
  async function history(older = false) {
    const threadId = active?.id;
    const stamp = generation, connection = ws, initialTurnRevision = turnRevision;
    const current = () => stamp === generation && ws === connection && ready;
    if (!threadId || historyLoading) return;
    historyLoading = true;
    showMoreMessages();
    try {
      const page = await rpc('thread/turns/list',{threadId,cursor:turnCursor || undefined,
        limit:older ? 20 : 10,itemsView:'summary',sortDirection:'desc'});
      if (!current()) return;
      const fragment = document.createDocumentFragment();
      const firstVisible = messageRows.firstElementChild;
      const offset = firstVisible?.getBoundingClientRect().top;
      const newestTurn = page.data[0];
      if (!older) restoreActiveTurn(newestTurn,initialTurnRevision);
      for (const turn of page.data) {
        if (turn.status === 'interrupted') settleInterruptedQuestions(threadId,turn.id);
        if (historySections.has(turn.id)) continue;
        const section = document.createElement('div');
        historySections.set(turn.id,section);
        renderHistoryTurn(threadId,turn,turn.items || [],section);
        fragment.prepend(section);
      }
      messageRows.prepend(fragment);
      if (!older && !page.data.length) waitingForMessage = false;
      if (firstVisible) transcript.scrollTop += firstVisible.getBoundingClientRect().top - offset;
      else transcript.scrollTop = transcript.scrollHeight;
      historyRetry = '';
      turnCursor = page.nextCursor || null;

      // Keep only one history request in flight so live traffic can share the socket.
      const details = historyDetails = historyDetails.then(async () => {
        for (const turn of page.data) {
          if (!current()) return;
          if (turn.itemsView !== 'summary' && turn.itemsView !== 'notLoaded') continue;
          const items = [];
          let cursor;
          try {
            do {
              const part = await rpc('thread/items/list',{threadId,turnId:turn.id,cursor,limit:64,
                deferOutput:{commandExecution:true,mcpToolCall:true}});
              if (!current()) return;
              for (const entry of part.data) {
                if (entry.outputDeferred) entry.item.lazyTurn = turn.id;
                items.push(entry.item);
              }
              cursor = part.nextCursor;
            } while (cursor);
          } catch {
            continue;
          }
          const followBottom = transcript.scrollHeight - transcript.scrollTop - transcript.clientHeight < 120;
          const waiting = waitingForMessage;
          renderHistoryTurn(threadId,turn,items,historySections.get(turn.id),true);
          if (waiting && !waitingForMessage) controls();
          if (followBottom) transcript.scrollTop = transcript.scrollHeight;
        }
      }).catch(() => {}).finally(() => {
        if (current()) {
          if (!older) waitingForMessage = false;
          for (const q of questionList(threadId))
            if (q.structured && q.state !== 'disconnected') renderQuestion(q);
          controls();
        }
      });
      return {details,newestTurn,revision:initialTurnRevision};
    } catch (err) {
      if (current()) {
        historyRetry = older ? 'older' : 'first';
        if (!older) waitingForMessage = false;
      }
      throw err;
    } finally {
      if (stamp === generation && ws === connection) {
        historyLoading = false;
        controls();
      }
    }
  }
  async function selectThread(thread) {
    if (busy) return;
    newDraft(false);
    const stamp = generation;
    active = thread;
    selection(thread.id);
    restoreQuestionRecords(thread.id);
    byId('codex-title').textContent = thread.name || thread.preview || '未命名对话';
    renderThreads();
    waitingForMessage = true;
    restoringQuestion = true;
    controls();
    const resumeRevision = turnRevision;
    const resume = threadResume = adminView() && !thread.archived ? rpc('thread/resume',{threadId:thread.id}) : null;
    restoringModel = !!resume;
    const initialHistory = history();
    const preferences = resume?.then(async result => {
      if (stamp !== generation) return;
      if (resumeRevision === turnRevision && result.thread?.status) active.status = result.thread.status;
      const initial = await initialHistory;
      if (stamp !== generation) return;
      if (initial) restoreActiveTurn(initial.newestTurn,initial.revision);
      controls();
      await modelLoad;
      if (stamp !== generation || !restoringModel) return;
      restoringModel = false;
      if (result.model && models.some(m => m.model === result.model)) {
        model.value = result.model;
        loadEffort(result.reasoningEffort);
      }
    }, err => {
      if (threadResume === resume) {
        threadResume = null;
        restoringModel = false;
      }
      throw err;
    });
    try {
      const [initial] = await Promise.all([initialHistory, preferences]);
      await initial?.details;
      if (stamp === generation) {
        for (const q of questionList(thread.id)) if (q.state === 'disconnected') resolveQuestion(q,'closed');
        if (!panel.hidden) showQuestion();
      }
    } finally {
      if (stamp === generation) {restoringQuestion = false; controls();}
    }
  }
  function scheduleReconnect() {
    clearTimeout(retryTimer);
    if (panel.hidden) return;
    retryTimer = setTimeout(() => {
      if (!panel.hidden) connect();
    }, retryDelay);
    retryDelay = Math.min(10000, retryDelay * 2);
  }
  function connect() {
    if (window.clAccount?.checked && !window.clAccount.signed) { window.clAccount.check(); return; }
    if (ws && ws.readyState !== WebSocket.CLOSED) return;
    clearTimeout(retryTimer);
    const url = new URL('/api/codex/socket',location.href);
    url.protocol = 'wss:';
    const warm=window.clEarlySocket;window.clEarlySocket=null;
    const connection=warm && warm.readyState<=WebSocket.OPEN ? warm : new WebSocket(url);
    ws = connection;
    const openDeadline = setTimeout(() => connection.close(), 10000);
    connection.onmessage = e => {
      try {event(JSON.parse(e.data));}
      catch {localStatus('无法读取 Codex 后台消息',true);}
    };
    connection.onopen = async () => {
      clearTimeout(openDeadline);
      const initDeadline = setTimeout(() => connection.close(), 10000);
      try {
        let signed;
        if(connection.accountReady) {
          signed=await connection.accountReady;
          if(signed===null)throw new Error('Codex 连接初始化失败');
        } else {
          await rpc('initialize');
          if(ws!==connection || connection.readyState!==WebSocket.OPEN)return;
          connection.send(JSON.stringify({method:'initialized'}));
          signed=Boolean((await rpc('account/read')).account);
        }
        clearTimeout(initDeadline);
        if(ws!==connection || connection.readyState!==WebSocket.OPEN)return;
        window.clAccount?.accept(signed);
        if(!signed){connection.close();return;}
        ready = true;
        waitingForMessage = true;
        controls();
        retryDelay = 1000;
        const stamp = generation;
        const threadPage = loadThreads();
        modelLoad = loadModels().then(controls).catch(showError);
        loadProjects().catch(showError);
        refreshQuota();
        await threadPage;
        if (ws !== connection || generation !== stamp) return;
        loadBots().catch(() => {});
        const id = selection();
        let previous = threads.find(thread => thread.id === id);
        if (!previous && id && !active) {
          try {
            const result = await rpc('thread/read',{threadId:id,includeTurns:false});
            previous = result.thread;
          } catch {}
        }
        const waiting = threads.find(thread => thread.status?.activeFlags?.includes('waitingOnUserInput'));
        const target = active || waiting || previous || threads[0];
        if (generation === stamp) {
          if (target) await selectThread(target);
          else waitingForMessage = false;
        }
      } catch(err) {
        if (!active) waitingForMessage = false;
        if (ws === connection && connection.readyState === WebSocket.OPEN) {
          showError(err);
          if (!ready) connection.close();
        }
      } finally {
        clearTimeout(initDeadline);
      }
      controls();
    };
    if(connection===warm && connection.readyState===WebSocket.OPEN)queueMicrotask(connection.onopen);
    connection.onclose = () => {
      clearTimeout(openDeadline);
      ready = false;
      turnOutcome = null;
      sending = '';
      busy = false;
      waitingForMessage = !!active;
      threadResume = null;
      restoringModel = false;
      running = null;
      for (const call of pending.values()) {
        clearTimeout(call.timer);
        call.reject(new Error('连接已断开'));
      }
      pending.clear();
      for (const list of questions.values()) {
        for (const q of list) {
          if (q.structured && q.state === 'pending') q.state = 'disconnected';
          renderQuestion(q);
        }
      }
      if (dialog.open) dialog.close();
      restoringQuestion = false;
      controls();
      scheduleReconnect();
    };
  }
  function showError(err) {
    if (ready || err.message !== '连接已断开') localStatus(err.message, true);
  }
  function click(id,task) {byId(id).onclick=()=>Promise.resolve().then(task).catch(showError);}
  function renderDraftFiles() {
    const entries = draftFiles.map(attachment=>{
      const row = document.createElement('li');
      const name = document.createElement('span');
      name.textContent = name.title = attachment.file.name;
      const remove = document.createElement('button');
      remove.type = 'button';
      remove.textContent = '×';
      remove.setAttribute('aria-label','移除 ' + attachment.file.name);
      remove.onclick = () => {
        if (!adminView() || busy || sendingDraft) return;
        draftFiles = draftFiles.filter(file=>file !== attachment);
        renderDraftFiles();
      };
      row.append(name,remove);
      return row;
    });
    draftFileList.replaceChildren(...entries);
    draftFileList.hidden = !entries.length;
  }
  if (attachButton && attachmentPicker && draftFileList) {
    attachButton.onclick = () => {
      if (adminView() && !busy && !sendingDraft) attachmentPicker.click();
    };
    attachmentPicker.onchange = () => {
      if (!adminView() || busy || sendingDraft) return;
      let problem = '';
      for (const file of attachmentPicker.files) {
        if (draftFiles.length >= attachmentLimit) {
          problem = '每条消息最多发送 ' + attachmentLimit + ' 个附件';
          break;
        }
        if (file.size > 64*1024*1024) {
          problem = file.name + ' 超过 64 MiB';
          continue;
        }
        draftFiles.push({file,id:''});
      }
      attachmentPicker.value = '';
      renderDraftFiles();
      if (problem) localStatus(problem,true);
    };
  }
  async function uploadAttachment(attachment, index, total, connection) {
    if (attachment.id) return attachment.id;
    const part = (index+1) + '/' + total, label = '附件 ' + part;
    return new Promise((resolve,reject) => {
      const request = new XMLHttpRequest();
      let timer, loaded = 0, saving = false;
      const notice = text => {
        if (ws === connection && ready && sending !== text) {
          sending = text;
          controls();
        }
      };
      const watch = () => {
        clearTimeout(timer);
        timer = setTimeout(() => request.abort(),30000);
      };
      request.open('POST',attachmentRoute + encodeURIComponent(attachment.file.name));
      request.responseType = 'json';
      request.setRequestHeader('X-OpenStick-Request','1');
      request.setRequestHeader('Content-Type','application/octet-stream');
      request.upload.onprogress = event => {
        if (event.loaded <= loaded) return;
        loaded = event.loaded;
        watch();
        const percent = event.lengthComputable && event.total ? Math.floor(100*loaded/event.total) + '% · ' : '';
        notice(percent + '上传 ' + part);
      };
      request.upload.onload = () => {
        saving = true;
        notice('100% · 待回执 ' + part);
        watch();
      };
      request.onload = () => {
        if (request.status < 200 || request.status >= 300 || !request.response?.id) {
          reject(new Error(request.response?.error || label + '上传失败，请重试'));
          return;
        }
        attachment.id = request.response.id;
        resolve(attachment.id);
      };
      request.onerror = () => reject(new Error(label + '上传连接中断，请重试'));
      request.onabort = () => reject(new Error(label + (saving ? '等待网站确认超时，请重试' : '上传 30 秒没有进展，请重试')));
      request.onloadend = () => clearTimeout(timer);
      notice('0% · 上传 ' + part);
      watch();
      request.send(attachment.file);
    });
  }
  async function appendMessage(text, attachments = []) {
    if ((!text && !attachments.length) || !ready || waitingForMessage || busy || active?.archived)
      throw new Error('Codex 尚未准备好接收消息');
    const connection = ws;
    turnOutcome = null;
    busy = true;
    sending = attachments.length ? '正在上传附件' : running ? '正在追加消息' : '正在发送';
    controls();
    try {
      const input = text ? [{type:'text',text,text_elements:[]}] : [];
      for (const [index,attachment] of attachments.entries()) {
        const id = await uploadAttachment(attachment,index,attachments.length,connection);
        if (ws !== connection || !ready) throw new Error('连接已断开');
        input.push({type:'attachment',id});
      }
      sending = running ? '正在追加消息' : '正在发送';
      controls();
      if (active?.status?.type === 'notLoaded') {
        const resumed = await (threadResume || rpc('thread/resume',{threadId:active.id}));
        if (ws !== connection || !ready) throw new Error('连接已断开');
        if (resumed.thread?.status) active.status = resumed.thread.status;
      }
      if (!active) {
        const project = projects.find(p => p.id===workspace.value);
        const created = await rpc('thread/start',{cwd:project?.roots[0]?.path,projectId:project?.id,model:model.value || undefined});
        active = created.thread;
        selection(active.id);
        byId('codex-title').textContent = active.name || (text || attachments[0]?.file.name).slice(0,80);
      }
      for (let attempt = 0; running && attempt < 2; attempt++) {
        const expected = running, revision = turnRevision;
        try {
          await rpc('turn/steer',{threadId:active.id,expectedTurnId:expected,input});
          return;
        } catch(err) {
          // These replies guarantee that the input was not accepted.
          const actual = err.message === 'no active turn to steer' ? null :
            /^expected active turn id \x60[^\x60]+\x60 but found \x60([^\x60]+)\x60$/.exec(err.message)?.[1];
          if (actual === undefined) throw err;
          if (turnRevision === revision) {
            turnRevision++;
            running = actual;
            active.status = {type:actual ? 'active' : 'idle'};
          }
          if (running && attempt === 1) throw err;
        }
      }
      sending = '正在发送';
      controls();
      const startedAt = turnRevision;
      const output = await rpc('turn/start',{threadId:active.id,input,
        model:restoringModel ? undefined : model.value || undefined,
        effort:restoringModel ? undefined : effort.value || undefined});
      if (turnRevision === startedAt && output.turn.status === 'inProgress') {
        turnRevision++;
        running = output.turn.id;
        active.status = {type:'active'};
      }
    } finally {
      if (ws === connection) {sending = ''; busy = false; controls();}
    }
  }
  byId('codex-form').onsubmit = async e => {
    e.preventDefault();
    if (!adminView() || sendingDraft) return;
    const draft = message.value;
    const attachments = draftFiles.slice();
    if (!draft.trim() && !attachments.length) return;
    sendingDraft = true;
    try {
      await appendMessage(draft.trim(),attachments);
      if (message.value === draft) message.value = '';
      if (attachments.length) {
        draftFiles = [];
        renderDraftFiles();
      }
    } catch(err) {showError(err);}
    finally {sendingDraft = false; controls();}
  };
  let questionReaders=[];
  function showQuestion(q = pendingQuestion(active?.id)) {
    if (!ready || !q || q.threadId !== active?.id || q.state !== 'pending' || dialog.open) return;
    openQuestion = q;
    const fields=byId('codex-question-fields');
    byId('codex-question-error').textContent='';
    fields.replaceChildren();
    questionReaders=q.parts.filter(part=>q.structured || !asyncAnswers.get(q.threadId)?.has(part.id)).map((part,index)=>{
      const field=document.createElement('fieldset');
      const heading=document.createElement('legend');
      heading.textContent=part.question || part.header || '请输入答案';
      field.append(heading);
      const options=part.options || [];
      for (const option of options) {
        const row=document.createElement('label');
        row.className='answer-option';
        const radio=document.createElement('input');
        radio.type='radio';radio.name='question-'+index;radio.value=option.label;
        const text=document.createElement('span');
        text.textContent=option.label;
        if (option.description) text.append(Object.assign(document.createElement('small'),{textContent:option.description}));
        row.append(radio,text);field.append(row);
      }
      let custom;
      if (part.isOther || !options.length) {
        custom=document.createElement(part.isSecret?'input':'textarea');
        if (part.isSecret) custom.type='password';
        custom.maxLength=10000;
        custom.placeholder=options.length?'或者填写自定义答案':'填写答案';
        custom.setAttribute('aria-label',custom.placeholder);
        field.append(custom);
      }
      fields.append(field);
      return ()=>[part,custom?.value.trim() || field.querySelector('input[type=radio]:checked')?.value || ''];
    });
    dialog.showModal();
  }
  byId('codex-question-form').onsubmit=async e=>{
    e.preventDefault();
    if (!adminView()) return;
    const q = openQuestion;
    if (!q || q.threadId !== active?.id || q.state !== 'pending') return;
    const responses=questionReaders.map(read=>read()).filter(([part])=>
      q.structured || !asyncAnswers.get(q.threadId)?.has(part.id));
    if (responses.some(([,answer])=>!answer)) {
      byId('codex-question-error').textContent='请回答弹窗中的所有问题';
      return;
    }
    const submit=byId('codex-question-submit');
    submit.disabled=true;
    submittingQuestion = true;
    try {
      if (q.structured) {
        await rpc('codexlink/answer',{requestId:q.requestId,answers:Object.fromEntries(responses.map(([part,value])=>[part.id,{answers:[value]}]))});
      } else {
        const body = JSON.stringify(responses.map(([part,answer])=>({questionItemId:part.id,question:replyLabel(part.question),answer})))
          .replaceAll('<','\\u003c');
        await appendMessage('<send_user_message_question_reply>\n' + body + '\n</send_user_message_question_reply>');
      }
      resolveQuestion(q,'answered');
      if (dialog.open && openQuestion === q) dialog.close();
      localStatus(q.structured?'答案已提交':'答案已追加到对话');
    } catch(err){
      if (q.state === 'pending') byId('codex-question-error').textContent=err.message;
      else if (dialog.open && openQuestion === q) dialog.close();
    } finally {submittingQuestion = false;submit.disabled=false;controls();}
  };
  dialog.addEventListener('close', () => { if (!dialog.open) openQuestion = null; });
  byId('codex-open-question').onclick=()=>showQuestion();
  byId('codex-question-later').onclick=()=>dialog.close();
  byId('codex-workspace').onchange=()=>{loadThreads().catch(showError);controls();};
  byId('codex-current').onchange=archived.onchange=()=>loadThreads().catch(showError);
  model.onchange=()=>{restoringModel = false; loadEffort();};
  click('codex-new',newDraft);
  click('codex-more',()=>loadThreads(true));
  click('codex-old-messages',()=>history(historyRetry !== 'first'));
  click('codex-stop',async()=>{
    if (active && running) await rpc('turn/interrupt',{threadId:active.id,turnId:running});
  });
  async function deleteThread(thread) {
    const {id} = thread;
    const name = thread.name || thread.preview || '未命名对话';
    if (!await window.siteConfirm('删除对话', '永久删除「' + name + '」？')) return;
    if (active?.id === id && running) throw new Error('请先停止当前对话');
    const result = await rpc('thread/delete',{threadId:id,confirm:true});
    if (active?.id === id) newDraft();
    await Promise.all([loadThreads(),loadBots().catch(() => {})]);
    localStatus(result?.qqUnbindFailed ? '对话已删除，机器人解绑保存失败' : '对话已删除',!!result?.qqUnbindFailed);
  }
  async function renameThread(thread) {
    const {id} = thread;
    const name = (await window.sitePrompt('新的对话名称',thread.name || thread.preview || ''))?.trim();
    if (!name) return;
    if (name.length > 120) throw new Error('对话名称最多 120 个字符');
    await rpc('thread/name/set',{threadId:id,name});
    if (active?.id === id) {
      active.name = name;
      byId('codex-title').textContent = name;
    }
    await loadThreads();
    localStatus('对话已改名');
  }
  click('codex-unarchive',async()=>{
    if (!active?.archived) return;
    await rpc('thread/unarchive',{threadId:active.id});
    byId('codex-current').checked=true;
    await selectThread({...active,archived:false});
    await loadThreads();
  });
  click('codex-delete-project',async()=>{
    const project = projects.find(p => p.id===workspace.value);
    if (!project || !await window.siteConfirm('删除工作区', '删除工作区「' + project.name + '」的登记？目录文件和对话会保留。')) return;
    await rpc('project/delete',{projectId:project.id,confirm:true});
    await loadProjects();
    await loadThreads();
    localStatus('已删除工作区登记');
  });
  click('codex-add-project',async()=>{
    const path = (await window.sitePrompt('codexlink 上的已有目录', '/home/codex/Documents'))?.trim();
    if (!path) return;
    if (!path.startsWith('/')) throw new Error('请填写绝对路径');
    const name = (await window.sitePrompt('工作区名称',path.split('/').filter(Boolean).at(-1)))?.trim();
    if (!name) return;
    const key = Array.from(crypto.getRandomValues(new Uint8Array(16)),b=>b.toString(16).padStart(2,'0')).join('');
    const result = await rpc('project/create',{name,roots:[{path}],idempotencyKey:key});
    await loadProjects();
    if (result.project?.id) workspace.value=result.project.id;
    await loadThreads();
  });
  window.openCodexPanel = () => {if (siteRole && !panel.hidden) {connect();refreshQuota();showQuestion();}};
  sessionReady.then(window.openCodexPanel).catch(() => {});
})();
