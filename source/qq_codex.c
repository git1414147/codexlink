#include "qq_wire.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    int needs_input;
    int manage_approvals;
    enum qq_permission permission;
    const struct qq_callbacks *callbacks;
    void *context;
    struct approval pending[8];
    size_t pending_count;
};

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
    char *copy = strndup(message,n);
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

static void send_decision(struct exchange *e, const struct approval *request, int accept) {
    json_object *result = json_object_new_object(), *packet = json_object_new_object();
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
        json_object_object_add(result,"scope",json_object_new_string("turn"));
    } else {
        const char *decision = accept && allowed_decision(request,"accept") ? "accept" :
            allowed_decision(request,"decline") ? "decline" : "cancel";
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
            e->callbacks->ask(e->context,description)) {
            request->deadline = qq_monotime()+90000;
            return;
        }
        send_decision(e,request,0);
    } else {
        int decision = e->callbacks->decision(e->context);
        int expired = qq_monotime() >= request->deadline;
        if (!decision && !expired) return;
        send_decision(e,request,decision > 0 && !expired);
    }
    remove_approval(e,0);
}

static void events(struct exchange *e, json_object *packet) {
    const char *method = json_text(packet, "method");
    json_object *params = get(packet, "params");
    if (!e->thread || strcmp(json_text(params, "threadId"), e->thread)) return;
    if (!strcmp(method,"serverRequest/resolved")) {
        json_object *id = get(params,"requestId");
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
        if (!*e->turn || !*id || !strcmp(e->turn,id)) e->needs_input=1;
        return;
    }
    if (*e->turn && strcmp(e->turn, id)) return;
    if (!strcmp(method,"turn/started") && !*e->turn && *id)
        snprintf(e->turn,sizeof(e->turn),"%s",id);
    if (!strcmp(method,"item/completed")) {
        answer(e,get(params,"item"));
        return;
    }
    if (!strcmp(method,"turn/completed")) {
        json_object *items=get(turn,"items");
        if (json_object_is_type(items,json_type_array)) {
            for (size_t i=0;i<json_object_array_length(items);i++) answer(e,json_object_array_get_idx(items,i));
        }
        e->finished=!strcmp(json_text(turn,"status"),"completed")?1:-1;
    }
}

static json_object *call(struct exchange *e, const char *method, json_object *params) {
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
        if (json_object_is_type(response,json_type_int) && json_object_get_int(response)==(int)id && !*json_text(packet,"method")) {
            json_object *value=json_object_get(get(packet,"result"));
            json_object_put(packet);
            return value;
        }
        events(e,packet);
        json_object_put(packet);
    }
    return NULL;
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

static void find_active_turn(struct exchange *e) {
    json_object *params=for_thread(e->thread);
    json_object_object_add(params,"limit",json_object_new_int(1));
    json_object_object_add(params,"sortDirection",json_object_new_string("desc"));
    json_object *page=call(e,"thread/turns/list",params), *data=get(page,"data");
    if (json_object_is_type(data,json_type_array) && json_object_array_length(data)) {
        json_object *turn=json_object_array_get_idx(data,0);
        if (!strcmp(json_text(turn,"status"),"inProgress"))
            snprintf(e->turn,sizeof(e->turn),"%s",json_text(turn,"id"));
    }
    if(page) json_object_put(page);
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
            if (!strcmp(state,"completed")) {
                json_object *items=get(turn,"items");
                if (json_object_is_type(items,json_type_array)) {
                    for (size_t j=0;j<json_object_array_length(items);j++) answer(e,json_object_array_get_idx(items,j));
                }
                e->finished=1;
            } else if (!strcmp(state,"failed") || !strcmp(state,"interrupted")) e->finished=-1;
            break;
        }
    }
    if (page) json_object_put(page);
}

char *qq_codex_reply(const char *thread,const char *text,const qq_settings *settings,
                     const struct qq_callbacks *callbacks,void *context) {
    struct exchange e={.wire={.fd=-1},.permission=settings->permission,.callbacks=callbacks,.context=context};
    char *result=NULL;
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
    int is_active=!strcmp(json_text(status,"type"),"active");
    json_object_put(reply);
    e.thread=thread;
    if (is_active && (settings->permission != QQ_ALLOW || *settings->model || *settings->effort)) {
        result = strdup("对话正在运行，请等当前回合结束后再发，机器人设置会在下一轮生效。");
        goto done;
    }
    if (is_active) {
        find_active_turn(&e);
        if (!*e.turn) goto done;
    }
    if(!callbacks->current(context)) goto done;
    e.finished=e.needs_input=0;
    free(e.answer);
    e.answer=NULL;
    params=for_thread(thread);
    json_object *input=json_object_new_array(), *item=json_object_new_object();
    json_object_object_add(item,"type",json_object_new_string("text"));
    json_object_object_add(item,"text",json_object_new_string(text));
    json_object_object_add(item,"text_elements",json_object_new_array());
    json_object_array_add(input,item);
    computer_input_context(input,thread);
    json_object_object_add(params,"input",input);
    if (*e.turn) {
        json_object_object_add(params,"expectedTurnId",json_object_new_string(e.turn));
        reply=call(&e,"turn/steer",params);
    } else {
        const char *policy = settings->permission == QQ_ALLOW ? "{\"type\":\"dangerFullAccess\"}" :
            "{\"type\":\"readOnly\",\"networkAccess\":false}";
        json_object_object_add(params,"sandboxPolicy",json_tokener_parse(policy));
        json_object_object_add(params,"approvalPolicy",json_object_new_string(settings->permission == QQ_ASK ? "on-request" : "never"));
        if (settings->permission == QQ_ASK)
            json_object_object_add(params,"approvalsReviewer",json_object_new_string("user"));
        if (*settings->model) json_object_object_add(params,"model",json_object_new_string(settings->model));
        if (*settings->effort) json_object_object_add(params,"effort",json_object_new_string(settings->effort));
        e.manage_approvals = 1;
        reply=call(&e,"turn/start",params);
        if(reply && !*e.turn) snprintf(e.turn,sizeof(e.turn),"%s",json_text(get(reply,"turn"),"id"));
    }
    if(!reply) goto done;
    json_object_put(reply);
    long long until=qq_monotime()+270000;
    long long next_read=qq_monotime()+2000;
    while(!e.finished&&!e.needs_input && qq_monotime()<until && callbacks->current(context)) {
        advance_approvals(&e);
        json_object *packet=NULL;
        int read=qq_wire_read(&e.wire,&packet,750,8U<<20);
        if(read>0) events(&e,packet);
        if(packet) json_object_put(packet);
        if(read<0) break;
        if(!subscribed&&!e.finished&&qq_monotime()>=next_read) {
            read_turn_result(&e);
            next_read=qq_monotime()+2000;
        }
    }
    if(e.finished==1 && e.answer) {
        result=e.answer;
        e.answer=NULL;
    } else if(e.needs_input) result=strdup("这轮对话需要你回答问题，请打开 CodexLink 网页继续。");
    else if(e.finished==-1) result=strdup("这轮 Codex 对话已中断，请查看网页或重试。");
    else if(qq_monotime()>=until) result=strdup("Codex 仍在处理，回复已超出 QQ 消息时限，请在网页查看结果。");
done:
    while (e.pending_count) {
        send_decision(&e,&e.pending[0],0);
        remove_approval(&e,0);
    }
    free(e.answer);
    qq_wire_close(&e.wire);
    return result;
}
