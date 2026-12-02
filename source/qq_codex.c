#include "qq_wire.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static json_object *get(json_object *object, const char *key) {
    json_object *found = NULL;
    if (json_object_is_type(object, json_type_object)) json_object_object_get_ex(object, key, &found);
    return found;
}

enum approval_kind { APPROVAL_NONE, APPROVAL_COMMAND, APPROVAL_FILES, APPROVAL_PERMISSIONS };

struct approval {
    json_object *id, *params;
    enum approval_kind kind;
    long long deadline;
};

struct exchange {
    qq_wire wire;
    unsigned request;
    const char *thread;
    char turn[48];
    char *answer;
    int finished;
    json_object *questions,*seen_items,*seen_requests,*receipts,*progress_ids;
    long long question_due,progress_due;
    json_object *elsewhere;
    char progress[3300];
    int manage_approvals;
    const char *pending_client_id;
    int saw_pending_input;
    enum qq_permission permission;
    const struct qq_callbacks *callbacks;
    void *context;
    struct approval pending[8];
    size_t pending_count;
};

#define QQ_SILENT_REPLY "[[QQ_SILENT]]"

/* After changing these instructions, run codexlink-c --refresh-qq-prompt all. */
static const char qq_delivery_prompt[] =
    "<codexlink_qq_delivery>用户消息带有 codexlink_qq_origin 时来自 QQ。直接回复实际结果，"
    "省略排队或即将发送的确认。这个会话的 QQ 附件发送目录固定为 %s 。"
    "仅在 QQ 回合中，把要发到 QQ 的文件或图片放到该目录根层，每个最多 10 MiB，机器人会在回合结束后发送。"
    "用户明确要求存到网页文件分享时，先在该目录下创建 .share 子目录，把文件放进 .share，机器人会代存到网页的「文件分享 → QQ分享」。"
    "复制到这两个位置时用普通沙箱内的 mkdir 和 cp，不要主动申请额外权限，也不要尝试直接写网页的文件分享目录。"
    "如果文件已准备好且无需文字说明，或者用户明确要求静默且无需告知失败，最终回复只写 "
    QQ_SILENT_REPLY "。</codexlink_qq_delivery>";

static int silent_reply(const char *text) {
    const char *space=" \t\r\n";
    text+=strspn(text,space);
    size_t length=sizeof(QQ_SILENT_REPLY)-1;
    return !strncmp(text,QQ_SILENT_REPLY,length) && !text[length+strspn(text+length,space)];
}

static void answer(struct exchange *e, json_object *item) {
    if (strcmp(json_text(item, "type"), "agentMessage")) return;
    const char *phase = json_text(item, "phase");
    if (*phase && !strcmp(phase, "commentary")) return;
    const char *message = json_text(item, "text");
    if (!*message) return;
    size_t n = strlen(message);
    if (n > 3600) {
        n=3600;
        while (n && ((unsigned char)message[n]&0xc0)==0x80) n--;
    }
    char *copy = silent_reply(message) ? strdup("") : strndup(message,n);
    if (copy) { free(e->answer); e->answer=copy; }
}

static enum approval_kind approval_kind(const char *method) {
    if (!strcmp(method,"item/commandExecution/requestApproval")) return APPROVAL_COMMAND;
    if (!strcmp(method,"item/fileChange/requestApproval")) return APPROVAL_FILES;
    if (!strcmp(method,"item/permissions/requestApproval")) return APPROVAL_PERMISSIONS;
    return APPROVAL_NONE;
}

static int allowed_decision(const struct approval *request, const char *decision) {
    json_object *choices = get(request->params,"availableDecisions");
    if (!json_object_is_type(choices,json_type_array)) return 1;
    for (size_t i = 0; i < json_object_array_length(choices); i++) {
        json_object *choice = json_object_array_get_idx(choices,i);
        if (json_object_is_type(choice,json_type_string) && !strcmp(json_object_get_string(choice),decision)) return 1;
    }
    return 0;
}

static int allows_session(const struct approval *request) {
    if (request->kind == APPROVAL_PERMISSIONS) return 1;
    if (request->kind == APPROVAL_COMMAND &&
        !strcmp(json_text(request->params,"kind"),"humanCommand")) return 0;
    return allowed_decision(request,"acceptForSession");
}

static void send_decision(struct exchange *e, const struct approval *request, int accept) {
    json_object *result = json_object_new_object(), *packet = json_object_new_object();
    if (accept == 2 && !allows_session(request)) accept = 0;
    if (request->kind == APPROVAL_PERMISSIONS) {
        json_object *granted = json_object_new_object();
        json_object *permissions = get(request->params,"permissions");
        const char *names[] = {"network","fileSystem",NULL};
        for (const char **name = names; accept && *name; name++) {
            json_object *entry = get(permissions,*name);
            if (json_object_is_type(entry,json_type_object))
                json_object_object_add(granted,*name,json_object_get(entry));
        }
        json_object_object_add(result,"permissions",granted);
        json_object_object_add(result,"scope",json_object_new_string(accept==2 ? "session" : "turn"));
    } else {
        /* A rejected tool can be skipped. Cancellation aborts the turn. */
        const char *decision = "decline";
        if (accept==2) decision="acceptForSession";
        else if (accept==1 && allowed_decision(request,"accept")) decision="accept";
        json_object_object_add(result,"decision",json_object_new_string(decision));
    }
    json_object_object_add(packet,"id",json_object_get(request->id));
    json_object_object_add(packet,"result",result);
    (void)qq_wire_send(&e->wire,packet);
    json_object_put(packet);
}

static void remove_approval(struct exchange *e, size_t index) {
    struct approval *request = &e->pending[index];
    if (index == 0 && request->deadline) e->callbacks->clear(e->context);
    json_object_put(request->id);
    json_object_put(request->params);
    e->pending_count--;
    memmove(request,request+1,(e->pending_count-index)*sizeof(*request));
}

static int describe_approval(const struct approval *request, char *description, size_t size) {
    const char *kind = "文件修改", *details = json_text(request->params,"grantRoot");
    json_object *network = get(request->params,"networkApprovalContext");
    if (!json_object_is_type(network,json_type_object)) network = NULL;
    if (request->kind == APPROVAL_PERMISSIONS) {
        kind = "额外权限";
        json_object *permissions = get(request->params,"permissions");
        if (permissions) details = json_object_to_json_string_ext(permissions,JSON_C_TO_STRING_PLAIN);
    } else if (request->kind == APPROVAL_COMMAND) {
        kind = network ? "网络访问" : "命令执行";
        details = network ? json_text(network,"host") : json_text(request->params,"command");
    }
    const char *reason = json_text(request->params,"reason");
    const char *cwd = json_text(request->params,"cwd");
    int n = snprintf(description,size,"%s%s%s%s%s%s%s",kind,*details?"\n":"",details,
        *cwd?"\n目录：":"",cwd,*reason?"\n原因：":"",reason);
    return n >= 0 && (size_t)n < size;
}

static void advance_approvals(struct exchange *e) {
    if (!e->pending_count) return;
    struct approval *request = &e->pending[0];
    if (!request->deadline) {
        char description[3000];
        if (describe_approval(request,description,sizeof(description)) &&
            e->callbacks->ask(e->context,description,allows_session(request))) {
            request->deadline = qq_monotime()+90000;
            return;
        }
        send_decision(e,request,0);
    } else {
        int decision = e->callbacks->decision(e->context);
        int expired = qq_monotime() >= request->deadline;
        if (!decision && !expired) return;
        send_decision(e,request,decision > 0 && !expired ? decision : 0);
    }
    remove_approval(e,0);
}

#include "qq_questions.inc"

static void events(struct exchange *e, json_object *packet) {
    const char *method = json_text(packet, "method");
    json_object *params = get(packet, "params");
    if (!e->thread || strcmp(json_text(params, "threadId"), e->thread)) return;
    if (!strcmp(method,"serverRequest/resolved")) {
        json_object *id = get(params,"requestId");
        for (size_t i=0;id && e->questions && i<json_object_array_length(e->questions);i++) {
            json_object *q=json_object_array_get_idx(e->questions,i);
            if (!json_object_get_boolean(get(q,"async")) && json_object_equal(id,get(q,"id"))) {
                drop_question(e,i); break;
            }
        }
        for (size_t i = 0; id && i < e->pending_count; i++)
            if (json_object_equal(id,e->pending[i].id)) { remove_approval(e,i); break; }
        return;
    }
    enum approval_kind kind = approval_kind(method);
    json_object *rpc_id = get(packet,"id");
    if (kind && rpc_id) {
        if (!e->manage_approvals) return;
        const char *turn_id = json_text(params,"turnId");
        if (*e->turn && strcmp(e->turn,turn_id)) return;
        struct approval request = {.id=rpc_id,.params=params,.kind=kind};
        if (e->permission != QQ_ASK || e->pending_count == sizeof(e->pending)/sizeof(e->pending[0]) ||
            (kind != APPROVAL_PERMISSIONS && !allowed_decision(&request,"accept"))) {
            send_decision(e,&request,0);
            return;
        }
        for (size_t i = 0; i < e->pending_count; i++)
            if (json_object_equal(rpc_id,e->pending[i].id)) return;
        request.id = json_object_get(rpc_id);
        request.params = json_object_get(params);
        e->pending[e->pending_count++] = request;
        return;
    }
    json_object *turn = get(params, "turn");
    const char *id = turn ? json_text(turn, "id") : json_text(params,"turnId");
    if (!strcmp(method, "item/tool/requestUserInput")) {
        if (!*e->turn || !strcmp(e->turn,id)) queue_questions(e,rpc_id,get(params,"questions"),0);
        return;
    }
    if (e->questions && (!strcmp(method,"item/completed") || !strcmp(method,"item/started"))) {
        json_object *item=get(params,"item");
        if (!strcmp(json_text(item,"type"),"userMessage")) {
            if (e->pending_client_id && !strcmp(e->turn,id) &&
                !strcmp(json_text(item,"clientId"),e->pending_client_id)) e->saw_pending_input=1;
            observe_receipts(e,get(item,"content"));
        }
    }
    if (*e->turn && strcmp(e->turn, id)) return;
    if (!strcmp(method,"turn/started") && !*e->turn && *id)
        snprintf(e->turn,sizeof(e->turn),"%s",id);
    if (!strcmp(method,"item/completed")) {
        observe_item(e,get(params,"item"));
        return;
    }
    if (!strcmp(method,"turn/completed")) {
        json_object *items=get(turn,"items");
        if (json_object_is_type(items,json_type_array)) {
            for (size_t i=0;i<json_object_array_length(items);i++) observe_item(e,json_object_array_get_idx(items,i));
        }
        e->finished=!strcmp(json_text(turn,"status"),"completed")?1:-1;
    }
}

static json_object *call_packet(struct exchange *e, const char *method, json_object *params) {
    unsigned id=++e->request;
    json_object *packet=json_object_new_object();
    json_object_object_add(packet,"id",json_object_new_int((int)id));
    json_object_object_add(packet,"method",json_object_new_string(method));
    json_object_object_add(packet,"params",params);
    int sent=qq_wire_send(&e->wire,packet);
    json_object_put(packet);
    if (!sent) return NULL;
    long long until=qq_monotime()+10000;
    while(qq_monotime()<until) {
        int result=qq_wire_read(&e->wire,&packet,1000,8U<<20);
        if (result<0) { if(packet) json_object_put(packet); return NULL; }
        if (!result) continue;
        json_object *response=get(packet,"id");
        if (json_object_is_type(response,json_type_int) && json_object_get_int(response)==(int)id && !*json_text(packet,"method"))
            return packet;
        events(e,packet);
        json_object_put(packet);
    }
    return NULL;
}

static json_object *call(struct exchange *e, const char *method, json_object *params) {
    json_object *packet=call_packet(e,method,params);
    json_object *result=json_object_get(get(packet,"result"));
    json_object_put(packet);
    return result;
}

static int begin(struct exchange *e) {
    if (!qq_wire_open_app(&e->wire)) return 0;
    json_object *init=call(e,"initialize",json_tokener_parse(
        "{\"clientInfo\":{\"name\":\"codexlink-qq\",\"title\":\"CodexLink QQ\",\"version\":\"1.0\"},\"capabilities\":{\"experimentalApi\":true}}"));
    if (!init) return 0;
    json_object_put(init);
    json_object *note=json_tokener_parse("{\"method\":\"initialized\"}");
    int ok=qq_wire_send(&e->wire,note);
    json_object_put(note);
    return ok;
}

int qq_codex_settings_valid(const qq_settings *settings) {
    if (!*settings->model) return !*settings->effort;
    struct exchange e = {.wire={.fd=-1}};
    json_object *cursor = NULL;
    int valid = 0;
    if (begin(&e)) {
        for (unsigned page_no = 0; page_no < 10; page_no++) {
            json_object *params = json_object_new_object();
            json_object_object_add(params,"limit",json_object_new_int(50));
            if (cursor) json_object_object_add(params,"cursor",cursor);
            json_object *page = call(&e,"model/list",params);
            cursor = NULL;
            if (!page) break;
            json_object *list = get(page,"data");
            size_t count = json_object_is_type(list,json_type_array) ? json_object_array_length(list) : 0;
            for (size_t i = 0; i < count; i++) {
                json_object *model = json_object_array_get_idx(list,i);
                if (strcmp(settings->model,json_text(model,"model"))) continue;
                if (!*settings->effort) valid = 1;
                json_object *efforts = get(model,"supportedReasoningEfforts");
                size_t n = json_object_is_type(efforts,json_type_array) ? json_object_array_length(efforts) : 0;
                for (size_t j = 0; j < n; j++)
                    if (!strcmp(settings->effort,json_text(json_object_array_get_idx(efforts,j),"reasoningEffort"))) valid = 1;
                break;
            }
            if (!valid && *json_text(page,"nextCursor")) cursor = json_object_get(get(page,"nextCursor"));
            json_object_put(page);
            if (!cursor) break;
        }
    }
    if (cursor) json_object_put(cursor);
    qq_wire_close(&e.wire);
    return valid;
}

static json_object *for_thread(const char *id) {
    json_object *obj=json_object_new_object();
    json_object_object_add(obj,"threadId",json_object_new_string(id));
    return obj;
}

json_object *codex_delete_thread(const char *thread) {
    struct exchange e={.wire={.fd=-1}};
    json_object *packet=begin(&e) ? call_packet(&e,"thread/delete",for_thread(thread)) : NULL;
    qq_wire_close(&e.wire);
    return packet;
}

int qq_thread_exists(const char *thread) {
    if (!qq_thread_id(thread)) return 0;
    struct exchange e = {.wire={.fd=-1}};
    int exists=0;
    if (begin(&e)) {
        json_object *params=for_thread(thread);
        json_object_object_add(params,"includeTurns",json_object_new_boolean(0));
        json_object *reply=call(&e,"thread/read",params);
        if(reply) {
            exists=!strcmp(json_text(get(reply,"thread"),"id"),thread);
            json_object_put(reply);
        }
    }
    qq_wire_close(&e.wire);
    return exists;
}

static int find_active_turn(struct exchange *e) {
    json_object *params=for_thread(e->thread);
    json_object_object_add(params,"limit",json_object_new_int(1));
    json_object_object_add(params,"sortDirection",json_object_new_string("desc"));
    json_object *page=call(e,"thread/turns/list",params), *data=get(page,"data");
    if (json_object_is_type(data,json_type_array) && json_object_array_length(data)) {
        json_object *turn=json_object_array_get_idx(data,0);
        if (!strcmp(json_text(turn,"status"),"inProgress"))
            snprintf(e->turn,sizeof(e->turn),"%s",json_text(turn,"id"));
    }
    int valid=json_object_is_type(data,json_type_array);
    if(page) json_object_put(page);
    return valid;
}

int qq_interrupt(const char *thread, int (*current)(void *), void *context) {
    struct exchange e={.wire={.fd=-1},.thread=thread};
    int status=-1;
    if (begin(&e) && find_active_turn(&e) && current(context)) {
        status=0;
        if (*e.turn) {
            json_object *params=for_thread(thread);
            json_object_object_add(params,"turnId",json_object_new_string(e.turn));
            json_object *result=call(&e,"turn/interrupt",params);
            status=result ? 1 : -1;
            json_object_put(result);
        }
    }
    free(e.answer);
    qq_wire_close(&e.wire);
    return status;
}

static void read_turn_result(struct exchange *e) {
    if (!*e->turn) return;
    json_object *params=for_thread(e->thread);
    json_object_object_add(params,"limit",json_object_new_int(3));
    json_object_object_add(params,"sortDirection",json_object_new_string("desc"));
    json_object_object_add(params,"itemsView",json_object_new_string("full"));
    json_object *page=call(e,"thread/turns/list",params), *turns=get(page,"data");
    if (json_object_is_type(turns,json_type_array)) {
        for (size_t i=0;i<json_object_array_length(turns);i++) {
            json_object *turn=json_object_array_get_idx(turns,i);
            if (strcmp(json_text(turn,"id"),e->turn)) continue;
            const char *state=json_text(turn,"status");
            {
                json_object *items=get(turn,"items");
                if (json_object_is_type(items,json_type_array)) {
                    for (size_t j=0;j<json_object_array_length(items);j++) observe_item(e,json_object_array_get_idx(items,j));
                }
            }
            if (!strcmp(state,"completed")) e->finished=1;
            else if (!strcmp(state,"failed") || !strcmp(state,"interrupted")) e->finished=-1;
            break;
        }
    }
    if (page) json_object_put(page);
}

#define QQ_PROMPT_STATE "qq-prompts"
#define QQ_PROMPT_TOKEN_LEN 32

struct prompt_stamp {
    char sent[PATH_MAX];
    char token[2*QQ_PROMPT_TOKEN_LEN+1];
    int lock;
};

static int prompt_path(char path[PATH_MAX],const char *id,const char *suffix) {
    char name[96];
    snprintf(name,sizeof(name),QQ_PROMPT_STATE "/%s.%s",id,suffix);
    if (state_path(path,PATH_MAX,name)) return 1;
    errno=ENAMETOOLONG;
    return 0;
}

static int prompt_directory(void) {
    char path[PATH_MAX];
    if (!state_path(path,sizeof(path),QQ_PROMPT_STATE)) { errno=ENAMETOOLONG; return 0; }
    return mkdir(path,0700)==0 || errno==EEXIST;
}

static int read_prompt_stamp(const char *path,char *out,size_t length) {
    FILE *file=fopen(path,"r");
    if (!file) return errno==ENOENT ? 0 : -1;
    size_t count=fread(out,1,length,file);
    int valid=count==length && fgetc(file)==EOF && !ferror(file);
    fclose(file);
    return valid ? 1 : -1;
}

int qq_prompt_refresh(const char *thread) {
    if (strcmp(thread,"all") && !qq_thread_id(thread)) { errno=EINVAL; return 0; }
    char path[PATH_MAX], token[QQ_PROMPT_TOKEN_LEN+1];
    unsigned char random[QQ_PROMPT_TOKEN_LEN/2];
    if (!prompt_directory() || !prompt_path(path,thread,"refresh")) return 0;
    if (!random_data(random,sizeof(random))) { errno=EIO; return 0; }
    for (size_t i=0;i<sizeof(random);i++) snprintf(token+2*i,3,"%02x",random[i]);
    return write_atomic(path,token,QQ_PROMPT_TOKEN_LEN)==0;
}

static int prompt_pending(const char *thread,struct prompt_stamp *stamp) {
    char path[PATH_MAX], sent[sizeof(stamp->token)-1];
    if (!qq_thread_id(thread) || !prompt_directory() ||
        !prompt_path(path,thread,"lock") || !prompt_path(stamp->sent,thread,"sent")) return -1;
    stamp->lock=open(path,O_CREAT|O_CLOEXEC|O_RDWR|O_NOFOLLOW,0600);
    if (stamp->lock<0 || flock(stamp->lock,LOCK_EX|LOCK_NB)<0) return -1;

    /* Snapshot both refresh tokens before sending. A refresh during this
       turn stays pending because the acknowledgement saves this snapshot. */
    memset(stamp->token,'0',sizeof(sent));
    if (!prompt_path(path,"all","refresh") ||
        read_prompt_stamp(path,stamp->token,QQ_PROMPT_TOKEN_LEN)<0 ||
        !prompt_path(path,thread,"refresh") ||
        read_prompt_stamp(path,stamp->token+QQ_PROMPT_TOKEN_LEN,QQ_PROMPT_TOKEN_LEN)<0) return -1;
    int saved=read_prompt_stamp(stamp->sent,sent,sizeof(sent));
    return saved<0 ? -1 : !saved || memcmp(stamp->token,sent,sizeof(sent));
}

static void append_input_text(json_object *input,const char *text) {
    json_object *part=json_object_new_object();
    json_object_object_add(part,"type",json_object_new_string("text"));
    json_object_object_add(part,"text",json_object_new_string(text));
    json_object_object_add(part,"text_elements",json_object_new_array());
    json_object_array_add(input,part);
}

static json_object *steer_message(struct exchange *e,json_object *input,const char *client_id) {
    json_object *params=for_thread(e->thread);
    json_object_object_add(params,"input",input);
    json_object_object_add(params,"expectedTurnId",json_object_new_string(e->turn));
    if (client_id) json_object_object_add(params,"clientUserMessageId",json_object_new_string(client_id));
    return call(e,"turn/steer",params);
}

static int append_waiting_message(struct exchange *e,int allow_images) {
    char id[QQ_MESSAGE_ID_SIZE], client_id[QQ_MESSAGE_ID_SIZE+3];
    json_object *parts=e->callbacks->next_message(e->context,id,allow_images);
    if (!parts) return 1;
    json_object *input=codex_input(parts);
    json_object_put(parts);
    if (!input) return 0;
    append_input_text(input,"<codexlink_qq_origin>append</codexlink_qq_origin>");
    if (computer_input_context(input,e->thread,e,"append")<0) {
        json_object_put(input);
        return 0;
    }
    snprintf(client_id,sizeof(client_id),"qq:%s",id);
    e->pending_client_id=client_id;
    e->saw_pending_input=0;
    json_object *reply=steer_message(e,input,client_id);
    int accepted=reply || e->saw_pending_input;
    e->pending_client_id=NULL;
    computer_context_result(e,"append",accepted);
    json_object_put(reply);
    if (accepted) e->callbacks->message_accepted(e->context,id);
    return accepted;
}

char *qq_codex_reply(const char *thread,json_object *parts,const char *message_id,int *completed,json_object **followups,const qq_settings *settings,
                     const struct qq_callbacks *callbacks,void *context) {
    struct exchange e={.wire={.fd=-1},.permission=settings->permission,.callbacks=callbacks,.context=context};
    char *result=NULL;
    struct prompt_stamp stamp={.lock=-1};
    json_object *original_environments=NULL;
    int outbox_granted=0;
    if(!begin(&e)) goto done;
    json_object *params=for_thread(thread);
    json_object_object_add(params,"excludeTurns",json_object_new_boolean(1));
    json_object *reply=call(&e,"thread/resume",params);
    int subscribed=reply!=NULL;
    if(!reply) {
        // A new conversation can exist in memory before its first rollout is written.
        params=for_thread(thread);
        json_object_object_add(params,"includeTurns",json_object_new_boolean(0));
        reply=call(&e,"thread/read",params);
    }
    if(!reply) goto done;
    json_object *session=get(reply,"thread"), *status=get(session,"status");
    json_object *environments=get(session,"environments");
    if (settings->permission==QQ_ASK && json_object_is_type(environments,json_type_array) &&
        json_object_array_length(environments)==1) {
        json_object *local=json_object_array_get_idx(environments,0);
        if (!strcmp(json_text(local,"environmentId"),"local") &&
            json_object_is_type(get(local,"runtimeWorkspaceRoots"),json_type_array))
            original_environments=json_object_get(environments);
    }
    int is_active=!strcmp(json_text(status,"type"),"active");
    json_object_put(reply);
    e.thread=thread;
    /* A web or QQ turn can still be active when a queued message reaches us. */
    while (is_active && callbacks->current(context)) {
        e.turn[0]=0;
        if (!find_active_turn(&e)) goto done;
        if (!*e.turn) break;
        usleep(500000);
    }
    if(!callbacks->current(context)) goto done;
    const char *outbox=callbacks->outbox(context);
    if (!outbox) {
        result=strdup("暂时无法准备 QQ 附件目录，请稍后重试。");
        goto done;
    }
    e.turn[0]=0;
    e.finished=0;
    e.questions=json_object_new_array(); e.receipts=json_object_new_array();
    e.seen_items=json_object_new_object(); e.seen_requests=json_object_new_object();
    e.progress_ids=json_object_new_object(); e.elsewhere=json_object_new_object();
    free(e.answer);
    e.answer=NULL;
    params=for_thread(thread);
    if (message_id) {
        char client_id[QQ_MESSAGE_ID_SIZE+3];
        snprintf(client_id,sizeof(client_id),"qq:%s",message_id);
        json_object_object_add(params,"clientUserMessageId",json_object_new_string(client_id));
    }
    json_object *input=codex_input(parts);
    if (!input) { json_object_put(params); goto done; }
    int pending=prompt_pending(thread,&stamp);
    if (pending<0) {
        json_object_put(input);
        json_object_put(params);
        result=strdup("暂时无法读取 QQ 提示词标记，请稍后重试。");
        goto done;
    }
    append_input_text(input,"<codexlink_qq_origin/>");
    if (pending) {
        char instruction[1024];
        snprintf(instruction,sizeof(instruction),qq_delivery_prompt,outbox);
        append_input_text(input,instruction);
    }
    if (computer_input_context(input,thread,&e,"turn")<0) {
        json_object_put(input);
        json_object_put(params);
        result=strdup("电脑控制提示尚未确认，请稍后重试。");
        goto done;
    }
    json_object_object_add(params,"input",input);
    {
        const char *policy = settings->permission == QQ_ALLOW ? "{\"type\":\"dangerFullAccess\"}" :
            "{\"type\":\"readOnly\",\"networkAccess\":false}";
        if (original_environments) {
            /* Replace the implicit writable workspace with this turn's outbox. */
            json_object *roots=json_object_new_array();
            json_object_array_add(roots,json_object_new_string(outbox));
            json_object_object_add(params,"runtimeWorkspaceRoots",roots);
            policy="{\"type\":\"workspaceWrite\",\"excludeSlashTmp\":true,\"excludeTmpdirEnvVar\":true,\"networkAccess\":false}";
        }
        json_object_object_add(params,"sandboxPolicy",json_tokener_parse(policy));
        json_object_object_add(params,"approvalPolicy",json_object_new_string(settings->permission == QQ_ASK ? "on-request" : "never"));
        if (settings->permission == QQ_ASK)
            json_object_object_add(params,"approvalsReviewer",json_object_new_string("user"));
        if (*settings->model) json_object_object_add(params,"model",json_object_new_string(settings->model));
        if (*settings->effort) json_object_object_add(params,"effort",json_object_new_string(settings->effort));
        e.manage_approvals = 1;
        reply=call(&e,"turn/start",params);
        if(reply && !*e.turn) snprintf(e.turn,sizeof(e.turn),"%s",json_text(get(reply,"turn"),"id"));
        outbox_granted=original_environments && (reply || *e.turn);
    }
    computer_context_result(&e,"turn",reply!=NULL);
    if (reply && pending && write_atomic(stamp.sent,stamp.token,strlen(stamp.token))<0)
        fprintf(stderr,"Cannot save QQ prompt receipt: %s\n",strerror(errno));
    close(stamp.lock);
    stamp.lock=-1;
    if(!reply) goto done;
    json_object_put(reply);
    long long next_read=qq_monotime()+2000;
    int steer_failed=0, append_failed=0;
    while(e.finished>=0 && (!e.finished || json_object_array_length(e.questions)) && callbacks->current(context)) {
        advance_approvals(&e);
        advance_question(&e);
        if (*e.progress && qq_monotime()>=e.progress_due) {
            callbacks->progress(context,e.progress);
            e.progress[0]=0;
            e.progress_due=qq_monotime()+15000;
        }
        if (!e.finished && !steer_failed && json_object_array_length(e.receipts)) {
            json_object *input=receipt_input(e.receipts);
            if (!input) break;
            append_input_text(input,"<codexlink_qq_origin/>");
            reply=steer_message(&e,input,NULL);
            if (reply) {
                json_object_put(reply);
                json_object_array_del_idx(e.receipts,0,json_object_array_length(e.receipts));
            } else steer_failed=1;
        }
        if (e.finished && !json_object_array_length(e.questions)) break;
        if (!e.finished && *e.turn && !append_failed && !e.pending_count &&
            !json_object_array_length(e.questions) && !json_object_array_length(e.receipts) &&
            callbacks->next_message && callbacks->current(context))
            append_failed=!append_waiting_message(&e,message_id!=NULL);
        json_object *packet=NULL;
        int read=qq_wire_read(&e.wire,&packet,500,8U<<20);
        if(read>0) events(&e,packet);
        if(packet) json_object_put(packet);
        if(read<0) break;
        if(!subscribed&&!e.finished&&qq_monotime()>=next_read) {
            read_turn_result(&e);
            next_read=qq_monotime()+2000;
        }
    }
    if (*e.progress && callbacks->current(context)) callbacks->progress(context,e.progress);
    if (e.finished==1 && json_object_array_length(e.receipts)) *followups=receipt_input(e.receipts);
    *completed=e.finished==1;
    if(e.finished==1 && e.answer) {
        result=e.answer;
        e.answer=NULL;
    }
    else if(e.finished==-1) result=strdup("这轮 Codex 对话已中断，请查看网页或重试。");

done:
    if (outbox_granted) {
        e.manage_approvals=0;
        json_object *restore=for_thread(thread);
        json_object_object_add(restore,"environments",json_object_get(original_environments));
        json_object_object_add(restore,"sandboxPolicy",json_tokener_parse("{\"type\":\"readOnly\",\"networkAccess\":false}"));
        json_object *restored=call(&e,"thread/settings/update",restore);
        if (!restored) fprintf(stderr,"Could not restore QQ workspace settings for thread %s\n",thread);
        json_object_put(restored);
    }
    json_object_put(original_environments);
    if (stamp.lock>=0) close(stamp.lock);
    if (e.question_due) callbacks->dismiss(context);
    json_object_put(e.questions); json_object_put(e.receipts);
    json_object_put(e.seen_items); json_object_put(e.seen_requests); json_object_put(e.progress_ids); json_object_put(e.elsewhere);
    while (e.pending_count) {
        send_decision(&e,&e.pending[0],0);
        remove_approval(&e,0);
    }
    free(e.answer);
    qq_wire_close(&e.wire);
    return result;
}
