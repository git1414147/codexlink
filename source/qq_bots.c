#define _GNU_SOURCE
#include "qq_wire.h"
#include <ctype.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SLOTS 8
#define CHAT_API "https://api.sgroup.qq.com"
#define TOKEN_API "https://bots.qq.com/app/getAppAccessToken"
#define PROFILE_REFRESH_MS 20000

typedef struct {
    char id[25], secret[257], name[120], chat_url[256], thread[37], owner[100];
    char pair[13], status[60], auth[4096];
    qq_settings settings;
    char approval_code[13];
    unsigned approval_revision;
    int approval_decision;
    time_t pair_expires, token_expires;
    unsigned revision;
    int present, gateway, job, profile_busy, profile_verified;
    long long next_profile;
    char seen[16][192];
    unsigned next_seen;
} bot;

static bot bots[SLOTS];
static pthread_mutex_t guard=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed=PTHREAD_COND_INITIALIZER;
static int stopping, available;
static char file_path[PATH_MAX];

static json_object *value(json_object *obj,const char *key) {
    json_object *found=NULL;
    if(json_object_is_type(obj,json_type_object)) json_object_object_get_ex(obj,key,&found);
    return found;
}

static void string(json_object *obj,const char *key,const char *text) {
    json_object_object_add(obj,key,json_object_new_string(text));
}

static void copy(char *into,size_t size,const char *text) {
    size_t n=strlen(text);
    if(n>=size) {
        n=size-1;
        while(n && ((unsigned char)text[n]&0xc0)==0x80) n--;
    }
    memcpy(into,text,n);
    into[n]=0;
}

static int id_valid(const char *id) {
    size_t size=strlen(id);
    return size>0&&size<25&&strspn(id,"0123456789")==size;
}

static int key_valid(const char *key) {
    size_t size=strlen(key);
    if(size==0||size>256) return 0;
    for(const unsigned char *c=(const unsigned char *)key;*c;c++)
        if(*c<33||*c>126) return 0;
    return 1;
}

static int owner_valid(const char *owner) {
    size_t n=strlen(owner);
    if(!n||n>=100) return 0;
    for(const unsigned char *p=(const unsigned char *)owner;*p;p++)
        if(!isalnum(*p)&&*p!='_'&&*p!='-') return 0;
    return 1;
}

static int link_valid(const char *url) {
    static const char first[]="https://bot.q.qq.com/", second[]="https://q.qq.com/", third[]="https://qun.qq.com/";
    if(strncmp(url,first,sizeof(first)-1)&&strncmp(url,second,sizeof(second)-1)&&strncmp(url,third,sizeof(third)-1)) return 0;
    if(strlen(url)>=256) return 0;
    for(const unsigned char *p=(const unsigned char *)url;*p;p++) if(*p<33||*p>126||*p=='\\') return 0;
    return 1;
}

static bot *find(const char *id) {
    for(int i=0;i<SLOTS;i++) if(bots[i].present&&!strcmp(bots[i].id,id)) return &bots[i];
    return NULL;
}

static const char *permission_name(enum qq_permission permission) {
    if (permission == QQ_DENY) return "deny";
    if (permission == QQ_ASK) return "ask";
    return "allow";
}

static int settings_read(qq_settings *settings, json_object *form, int legacy) {
    const char *model = json_text(form,"model"), *effort = json_text(form,"effort");
    const char *permission = json_text(form,"permission");
    const char *efforts[] = {"none","minimal","low","medium","high","xhigh","max","ultra",NULL};
    int effort_valid = !*effort;
    for (const char **item = efforts; *item; item++) if (!strcmp(*item,effort)) effort_valid = 1;
    if (strlen(model) >= sizeof(settings->model) ||
        strspn(model,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._:-") != strlen(model) ||
        !effort_valid) return 0;
    if (!legacy && (!json_object_is_type(value(form,"model"),json_type_string) ||
                    !json_object_is_type(value(form,"effort"),json_type_string))) return 0;
    if (!strcmp(permission,"deny")) settings->permission = QQ_DENY;
    else if (!strcmp(permission,"ask")) settings->permission = QQ_ASK;
    else if (!strcmp(permission,"allow") || (legacy && !*permission)) settings->permission = QQ_ALLOW;
    else return 0;
    strcpy(settings->model,model);
    strcpy(settings->effort,effort);
    return 1;
}

static void settings_write(json_object *obj, const qq_settings *settings) {
    string(obj,"model",settings->model);
    string(obj,"effort",settings->effort);
    string(obj,"permission",permission_name(settings->permission));
}

static json_object *stored(const bot *b) {
    json_object *obj=json_object_new_object();
    string(obj,"id",b->id);
    string(obj,"key",b->secret);
    string(obj,"name",b->name);
    string(obj,"chatUrl",b->chat_url);
    string(obj,"threadId",b->thread);
    settings_write(obj,&b->settings);
    string(obj,"owner",b->owner);
    string(obj,"pair",b->pair);
    json_object_object_add(obj,"pairExpires",json_object_new_int64((int64_t)b->pair_expires));
    return obj;
}

static int save(void) {
    json_object *array=json_object_new_array();
    for(int i=0;i<SLOTS;i++) if(bots[i].present) json_object_array_add(array,stored(&bots[i]));
    const char *document=json_object_to_json_string_ext(array,JSON_C_TO_STRING_PLAIN);
    int result=write_atomic(file_path,document,strlen(document))==0;
    json_object_put(array);
    return result;
}

static int token(const char *id,const char *secret,char *auth,size_t size,time_t *expires) {
    json_object *payload=json_object_new_object(), *response=NULL;
    string(payload,"appId",id);
    string(payload,"clientSecret",secret);
    long status=qq_http(TOKEN_API,NULL,NULL,payload,&response);
    json_object_put(payload);
    const char *raw=json_text(response,"access_token");
    int result=0;
    if(status==200&&*raw&&strlen(raw)<size-7&&!strpbrk(raw,"\r\n")) {
        snprintf(auth,size,"QQBot %s",raw);
        int age=json_object_get_int(value(response,"expires_in"));
        *expires=time(NULL)+(age>120?age-90:60);
        result=1;
    }
    if(response) json_object_put(response);
    return result;
}

static int credentials(bot *b,char *auth) {
    char id[25], secret[257];
    pthread_mutex_lock(&guard);
    int active=b->present&&!stopping;
    if(active&&b->token_expires>time(NULL)&&b->auth[0]) {
        strcpy(auth,b->auth);
        pthread_mutex_unlock(&guard);
        return 1;
    }
    strcpy(id,b->id);
    strcpy(secret,b->secret);
    pthread_mutex_unlock(&guard);
    time_t expires=0;
    if(!active||!token(id,secret,auth,4096,&expires)) return 0;
    pthread_mutex_lock(&guard);
    active=b->present&&!stopping&&!strcmp(b->secret,secret);
    if(active) { strcpy(b->auth,auth); b->token_expires=expires; }
    pthread_mutex_unlock(&guard);
    return active;
}

static int active(bot *b) {
    pthread_mutex_lock(&guard);
    int current=b->present&&!stopping;
    pthread_mutex_unlock(&guard);
    return current;
}

static void status(bot *b,const char *text) {
    pthread_mutex_lock(&guard);
    if(b->present) copy(b->status,sizeof(b->status),text);
    pthread_mutex_unlock(&guard);
}

static void profile(bot *b,json_object *user,int from_api) {
    char name[sizeof(b->name)];
    const char *raw_name=json_text(user,"username");
    if(!*raw_name) raw_name=json_text(user,"name");
    copy(name,sizeof(name),raw_name);
    const char *url=json_text(user,"chat_url");
    if(!*url) url=json_text(user,"share_url");
    pthread_mutex_lock(&guard);
    if(!b->present) { pthread_mutex_unlock(&guard); return; }
    int updated=0;
    if(*name&&(from_api||!b->profile_verified)) {
        if(strcmp(name,b->name)) { strcpy(b->name,name); updated=1; }
        if(from_api) b->profile_verified=1;
    }
    if(link_valid(url)&&strcmp(url,b->chat_url)) { strcpy(b->chat_url,url); updated=1; }
    if(updated) save();
    pthread_mutex_unlock(&guard);
}

static void *refresh_profile(void *data) {
    bot *b=data;
    char auth[4096];
    if(credentials(b,auth)) {
        json_object *user=NULL;
        long status=qq_http(CHAT_API "/users/@me",auth,b->id,NULL,&user);
        if(status==200) profile(b,user,1);
        if(user) json_object_put(user);
        if(status==401) {
            pthread_mutex_lock(&guard);
            if(!strcmp(auth,b->auth)) b->token_expires=0;
            pthread_mutex_unlock(&guard);
        }
    }
    pthread_mutex_lock(&guard);
    b->profile_busy=0;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&guard);
    return NULL;
}

/* Called with guard held. Fetch profiles off the gateway and HTTP threads. */
static void schedule_profile(bot *b) {
    long long now=qq_monotime();
    if(stopping||!b->gateway||b->profile_busy||now<b->next_profile) return;
    b->next_profile=now+PROFILE_REFRESH_MS;
    b->profile_busy=1;
    pthread_t worker;
    if(pthread_create(&worker,NULL,refresh_profile,b)==0) pthread_detach(worker);
    else b->profile_busy=0;
}

static int send_text_seq(bot *b,const char *owner,const char *msg_id,const char *message,unsigned sequence) {
    char auth[4096], url[260], id[25];
    if(!owner_valid(owner)||!*msg_id||!credentials(b,auth)) return 0;
    pthread_mutex_lock(&guard);
    strcpy(id,b->id);
    pthread_mutex_unlock(&guard);
    snprintf(url,sizeof(url),CHAT_API "/v2/users/%s/messages",owner);
    json_object *payload=json_object_new_object();
    string(payload,"content",message);
    string(payload,"msg_id",msg_id);
    json_object_object_add(payload,"msg_type",json_object_new_int(0));
    json_object_object_add(payload,"msg_seq",json_object_new_int((int)sequence));
    long reply=qq_http(url,auth,id,payload,NULL);
    if(reply==401) {
        pthread_mutex_lock(&guard);
        b->token_expires=0;
        pthread_mutex_unlock(&guard);
        if(credentials(b,auth)) reply=qq_http(url,auth,id,payload,NULL);
    }
    json_object_put(payload);
    return reply>=200&&reply<300;
}

static int send_text(bot *b,const char *owner,const char *msg_id,const char *message) {
    return send_text_seq(b,owner,msg_id,message,1);
}

typedef struct {
    bot *b;
    unsigned revision, sequence;
    qq_settings settings;
    char msg_id[192], owner[100], thread[37];
    char *message;
    const char *simple_reply;
} job;

static int job_current(void *data) {
    const job *j=data;
    pthread_mutex_lock(&guard);
    int valid=j->b->present&&!stopping&&j->revision==j->b->revision;
    pthread_mutex_unlock(&guard);
    return valid;
}

static void clear_approval(void *context) {
    const job *j = context;
    pthread_mutex_lock(&guard);
    j->b->approval_code[0] = 0;
    j->b->approval_decision = 0;
    pthread_mutex_unlock(&guard);
}

static int send_approval(void *context, const char *description) {
    job *j = context;
    unsigned char bytes[6];
    char code[13], message[3600];
    if (!random_data(bytes,sizeof(bytes)) || j->sequence >= 4) return 0;
    for (size_t i = 0; i < sizeof(bytes); i++) snprintf(code+i*2,3,"%02x",bytes[i]);
    pthread_mutex_lock(&guard);
    if (stopping || !j->b->present || j->revision != j->b->revision) {
        pthread_mutex_unlock(&guard);
        return 0;
    }
    strcpy(j->b->approval_code,code);
    j->b->approval_revision = j->revision;
    j->b->approval_decision = 0;
    pthread_mutex_unlock(&guard);
    snprintf(message,sizeof(message),"Codex 请求权限：\n%s\n\n90 秒内回复 /allow %s 允许本次，或 /deny %s 拒绝。",
             description,code,code);
    if (send_text_seq(j->b,j->owner,j->msg_id,message,++j->sequence)) return 1;
    clear_approval(j);
    return 0;
}

static int read_approval(void *context) {
    const job *j = context;
    pthread_mutex_lock(&guard);
    int decision = j->b->approval_decision;
    pthread_mutex_unlock(&guard);
    return decision;
}

static const struct qq_callbacks callbacks = {
    .current = job_current, .ask = send_approval, .decision = read_approval, .clear = clear_approval
};

static void *handle_job(void *data) {
    job *j=data;
    char *reply=NULL;
    if(!j->simple_reply&&job_current(j)) reply=qq_codex_reply(j->thread,j->message,&j->settings,&callbacks,j);
    if(job_current(j)) {
        const char *text=j->simple_reply?j->simple_reply:reply?reply:"暂时无法收到 Codex 回复，请稍后重试。";
        if(!send_text_seq(j->b,j->owner,j->msg_id,text,++j->sequence))
            fprintf(stderr,"QQ passive response not delivered for app %s\n",j->b->id);
    }
    pthread_mutex_lock(&guard);
    j->b->job=0;
    j->b->approval_code[0]=0;
    j->b->approval_decision=0;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&guard);
    free(reply);
    free(j->message);
    free(j);
    return NULL;
}

static const char *accept_approval(bot *b, const char *owner, const char *message) {
    int decision;
    if (!strncmp(message,"/allow ",7)) decision = 1;
    else if (!strncmp(message,"/deny ",6)) decision = -1;
    else return NULL;
    const char *code = strchr(message,' ') + 1;
    size_t length = strcspn(code," \t\r\n");
    if (!b->job || strcmp(b->owner,owner) || b->approval_revision != b->revision ||
        !b->approval_code[0] || b->approval_decision || length != 12 ||
        code[length + strspn(code+length," \t\r\n")] || !constant_equal(code,b->approval_code,12))
        return "没有匹配的待审批请求，或审批码已失效。";
    b->approval_decision = decision;
    return decision > 0 ? "已收到允许决定。" : "已收到拒绝决定。";
}

static void incoming(bot *b,json_object *data) {
    json_object *author=value(data,"author");
    const char *owner=json_text(author,"user_openid"),*id=json_text(data,"id"),*msg=json_text(data,"content");
    if(!owner_valid(owner)||!*id||strlen(id)>=192||json_object_get_boolean(value(author,"bot"))) return;
    const char *plain=msg+strspn(msg," \r\n\t");
    pthread_mutex_lock(&guard);
    if(!b->present||stopping) { pthread_mutex_unlock(&guard); return; }
    for(unsigned i=0;i<16;i++) if(!strcmp(b->seen[i],id)) { pthread_mutex_unlock(&guard); return; }
    strcpy(b->seen[(b->next_seen++)%16],id);
    const char *reply = accept_approval(b,owner,plain);
    if (reply) {
        pthread_mutex_unlock(&guard);
        send_text(b,owner,id,reply);
        return;
    }
    if(!strncmp(plain,"/pair ",6)) {
        const char *code=plain+6;
        if(b->pair_expires>time(NULL)&&strlen(code)==12&&constant_equal(code,b->pair,12)) {
            bot before=*b;
            strcpy(b->owner,owner);
            b->pair[0]=0;
            b->pair_expires=0;
            b->revision++;
            if(save()) reply="私聊已配对。请在 CodexLink 网页把这个机器人绑定到一个对话。";
            else { *b=before; reply="暂时无法保存配对。"; }
        } else reply="配对码无效或已过期，请在网页重新获取。";
    } else if(!b->thread[0]) reply="当前没有绑定 Codex 对话，请在网页中绑定。";
    else if(!b->owner[0]||strcmp(b->owner,owner)) reply="此机器人尚未授权你的私聊，请在网页获取配对码。";
    else if(!*plain) reply="请发送文字消息。";
    else if(strlen(plain)>12000) reply="消息过长，请缩短后重试。";
    if(b->job) {
        pthread_mutex_unlock(&guard);
        send_text(b,owner,id,reply?reply:"正在处理上一条消息，请稍后再发。");
        return;
    }
    job *j=calloc(1,sizeof(*j));
    if(!j) { pthread_mutex_unlock(&guard); return; }
    j->b=b;
    j->revision=b->revision;
    j->settings=b->settings;
    j->simple_reply=reply;
    strcpy(j->thread,b->thread);
    strcpy(j->owner,owner);
    strcpy(j->msg_id,id);
    if(!reply) {
        j->message=strdup(plain);
        if(!j->message) { free(j); pthread_mutex_unlock(&guard); return; }
    }
    pthread_t worker;
    b->job=1;
    if(pthread_create(&worker,NULL,handle_job,j)==0) pthread_detach(worker);
    else { b->job=0; free(j->message); free(j); }
    pthread_mutex_unlock(&guard);
}

static int opcode(qq_wire *wire,int op,json_object *body) {
    json_object *packet=json_object_new_object();
    json_object_object_add(packet,"op",json_object_new_int(op));
    json_object_object_add(packet,"d",body);
    int sent=qq_wire_send(wire,packet);
    json_object_put(packet);
    return sent;
}

static void pause_gateway(bot *b,int seconds) {
    time_t end=time(NULL)+seconds;
    pthread_mutex_lock(&guard);
    struct timespec until={.tv_sec=end};
    while(b->present&&!stopping&&time(NULL)<end)
        if(pthread_cond_timedwait(&changed,&guard,&until)!=0) break;
    pthread_mutex_unlock(&guard);
}

static void *connect_gateway(void *data) {
    bot *b=data;
    char session[180]="";
    int64_t sequence=-1;
    int backoff=2;
    while(active(b)) {
        status(b,"正在连接");
        char auth[4096], gateway[1200];
        json_object *reply=NULL;
        qq_wire wire={.fd=-1};
        if(!credentials(b,auth)) {
            status(b,"QQ 授权失败");
            pause_gateway(b,backoff);
            if(backoff<32)backoff*=2;
            continue;
        }
        long result=qq_http(CHAT_API "/gateway",auth,b->id,NULL,&reply);
        copy(gateway,sizeof(gateway),json_text(reply,"url"));
        if(reply) json_object_put(reply);
        if(result==401) {
            pthread_mutex_lock(&guard);
            b->token_expires=0;
            pthread_mutex_unlock(&guard);
        }
        if(!active(b)) break;
        if(result!=200||!*gateway||!qq_wire_open_gateway(&wire,gateway,NULL)) {
            status(b,"QQ 网关暂不可用");
            pause_gateway(b,backoff);
            if(backoff<32)backoff*=2;
            continue;
        }
        long long deadline=qq_monotime()+12000,last_ack=qq_monotime(),next=0;
        int interval=30000;
        int hello=0;
        while(active(b)) {
            long long now=qq_monotime();
            if(!hello&&now>=deadline) break;
            if(hello&&now>=next) {
                if(now-last_ack>interval*3LL||!opcode(&wire,1,sequence<0?NULL:json_object_new_int64(sequence))) break;
                next=now+interval;
            }
            json_object *packet=NULL;
            int read=qq_wire_read(&wire,&packet,850,256U<<10);
            if(read<=0) { if(packet)json_object_put(packet); if(read<0) break; continue; }
            int op=json_object_get_int(value(packet,"op"));
            json_object *payload=value(packet,"d"),*seq=value(packet,"s");
            if(json_object_is_type(seq,json_type_int)) sequence=json_object_get_int64(seq);
            if(op==10&&!hello) {
                interval=json_object_get_int(value(payload,"heartbeat_interval"));
                if(interval<1000||interval>120000) interval=30000;
                hello=1;
                last_ack=qq_monotime();
                next=last_ack+interval;
                json_object *identify=json_object_new_object();
                string(identify,"token",auth);
                int operation=2;
                if(*session&&sequence>=0) {
                    operation=6;
                    string(identify,"session_id",session);
                    json_object_object_add(identify,"seq",json_object_new_int64(sequence));
                } else {
                    json_object_object_add(identify,"intents",json_object_new_int(1<<25));
                    json_object_object_add(identify,"shard",json_tokener_parse("[0,1]"));
                    json_object_object_add(identify,"properties",json_tokener_parse(
                        "{\"$os\":\"linux\",\"$browser\":\"CodexLink\",\"$device\":\"CodexLink\"}"));
                }
                if(!opcode(&wire,operation,identify)) { json_object_put(packet); break; }
            } else if(op==11) last_ack=qq_monotime();
            else if(op==1) {
                if(!opcode(&wire,1,sequence<0?NULL:json_object_new_int64(sequence))) { json_object_put(packet);break; }
            } else if(op==7||op==9) {
                if(op==9&&!json_object_get_boolean(payload)) { session[0]=0; sequence=-1; }
                json_object_put(packet);
                break;
            } else if(op==0) {
                const char *kind=json_text(packet,"t");
                if(!strcmp(kind,"READY")||!strcmp(kind,"RESUMED")) {
                    if(!strcmp(kind,"READY")) {
                        copy(session,sizeof(session),json_text(payload,"session_id"));
                        profile(b,value(payload,"user"),0);
                    }
                    backoff=2;
                    status(b,"已连接");
                } else if(!strcmp(kind,"C2C_MESSAGE_CREATE")) incoming(b,payload);
            }
            json_object_put(packet);
        }
        qq_wire_close(&wire);
        status(b,"正在重连");
        pause_gateway(b,backoff);
        if(backoff<32)backoff*=2;
    }
    pthread_mutex_lock(&guard);
    b->gateway=0;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&guard);
    return NULL;
}

static void start_gateway(bot *b) {
    if(fixture_mode||b->gateway) return;
    pthread_t thread;
    b->gateway=1;
    if(pthread_create(&thread,NULL,connect_gateway,b)==0) pthread_detach(thread);
    else { b->gateway=0; strcpy(b->status,"无法启动连接"); }
}

void qq_start(void) {
    if(!state_path(file_path,sizeof(file_path),"qq-bots.json")||!qq_wire_init()) return;
    available=1;
    json_object *list=json_object_from_file(file_path);
    if(!list) return;
    if(!json_object_is_type(list,json_type_array)) { json_object_put(list); available=0; return; }
    pthread_mutex_lock(&guard);
    for(size_t i=0;i<json_object_array_length(list)&&i<SLOTS;i++) {
        json_object *obj=json_object_array_get_idx(list,i);
        const char *id=json_text(obj,"id"),*secret=json_text(obj,"key");
        if(!id_valid(id)||!key_valid(secret)||find(id)) continue;
        bot *b=&bots[i];
        strcpy(b->id,id); strcpy(b->secret,secret);
        copy(b->name,sizeof(b->name),json_text(obj,"name"));
        if(!*b->name) snprintf(b->name,sizeof(b->name),"QQ 机器人 %s",id);
        const char *url=json_text(obj,"chatUrl"),*thread=json_text(obj,"threadId"),*owner=json_text(obj,"owner");
        if(link_valid(url)) strcpy(b->chat_url,url);
        if(qq_thread_id(thread)) strcpy(b->thread,thread);
        if (!settings_read(&b->settings,obj,1)) b->settings.permission = QQ_DENY;
        if(owner_valid(owner)) strcpy(b->owner,owner);
        b->pair_expires=(time_t)json_object_get_int64(value(obj,"pairExpires"));
        if(b->pair_expires>time(NULL)&&strlen(json_text(obj,"pair"))==12) strcpy(b->pair,json_text(obj,"pair"));
        b->present=1;
        strcpy(b->status,"等待连接");
        start_gateway(b);
    }
    pthread_mutex_unlock(&guard);
    json_object_put(list);
}

void qq_stop(void) {
    pthread_mutex_lock(&guard);
    stopping=1;
    pthread_cond_broadcast(&changed);
    for(;;) {
        int wait=0;
        for(int i=0;i<SLOTS;i++) wait|=bots[i].gateway|bots[i].job|bots[i].profile_busy;
        if(!wait) break;
        pthread_cond_wait(&changed,&guard);
    }
    pthread_mutex_unlock(&guard);
}

static int list_bots(struct mg_connection *conn) {
    json_object *result=json_object_new_object(),*list=json_object_new_array();
    pthread_mutex_lock(&guard);
    for(int i=0;i<SLOTS;i++) {
        bot *b=&bots[i];
        if(!b->present)continue;
        schedule_profile(b);
        json_object *item=json_object_new_object();
        string(item,"id",b->id);
        string(item,"name",b->name);
        string(item,"threadId",b->thread);
        settings_write(item,&b->settings);
        string(item,"status",b->status);
        if (b->chat_url[0]) {
            string(item,"chatUrl",b->chat_url);
        }
        json_object_object_add(item,"paired",json_object_new_boolean(b->owner[0]!=0));
        json_object_array_add(list,item);
    }
    pthread_mutex_unlock(&guard);
    json_object_object_add(result,"bots",list);
    return response_json(conn,200,result);
}

static int add(struct mg_connection *conn,const char *id,const char *secret) {
    if(!key_valid(secret)) return failure(conn,400,"机器人 Key 格式无效");
    char auth[4096]="";
    time_t expires=0;
    if(!fixture_mode&&!token(id,secret,auth,sizeof(auth),&expires))
        return failure(conn,400,"QQ 授权失败，请检查 ID、Key 和 QQ 平台的权限设置");
    pthread_mutex_lock(&guard);
    if(find(id)) { pthread_mutex_unlock(&guard); return failure(conn,409,"机器人已存在"); }
    bot *slot=NULL;
    for(int i=0;i<SLOTS;i++) if(!bots[i].present&&!bots[i].gateway&&!bots[i].job&&!bots[i].profile_busy) {slot=&bots[i];break;}
    if(!slot) { pthread_mutex_unlock(&guard); return failure(conn,409,"机器人数量已满，请先删除不用的机器人"); }
    memset(slot,0,sizeof(*slot));
    strcpy(slot->id,id); strcpy(slot->secret,secret);
    strcpy(slot->auth,auth); slot->token_expires=expires;
    snprintf(slot->name,sizeof(slot->name),"QQ 机器人 %s",id);
    strcpy(slot->status,"等待连接");
    slot->present=1;
    int ok=save();
    if(ok) start_gateway(slot);
    else memset(slot,0,sizeof(*slot));
    pthread_mutex_unlock(&guard);
    return ok?reply(conn,201,"application/json","",NULL,0):failure(conn,500,"无法保存机器人");
}

static int change(struct mg_connection *conn,const char *operation,const char *id,json_object *form) {
    const char *thread=json_text(form,"threadId");
    json_object *thread_field=value(form,"threadId");
    int bind=!strcmp(operation,"bind"), edit=!strcmp(operation,"settings");
    qq_settings next = {0};
    if (edit && (!qq_thread_id(thread) || !settings_read(&next,form,0) || !qq_codex_settings_valid(&next)))
        return failure(conn,400,"模型、推理强度或权限选项无效");
    if(bind&&(!json_object_is_type(thread_field,json_type_string)||(*thread&&
       (!qq_thread_id(thread)||!qq_thread_exists(thread)))))
        return failure(conn,400,"找不到该 Codex 对话");
    pthread_mutex_lock(&guard);
    bot *b=find(id);
    if(!b) { pthread_mutex_unlock(&guard); return failure(conn,404,"未找到机器人"); }
    bot before=*b;
    bot *previous=NULL;
    char replaced[37]="", code[13]="";
    if(bind) {
        if(!*thread&&strcmp(b->thread,json_text(form,"fromThreadId"))) {
            pthread_mutex_unlock(&guard);
            return failure(conn,409,"绑定已更新，请刷新后再试");
        }
        for(int i=0;*thread&&i<SLOTS;i++) {
            if(&bots[i]!=b&&bots[i].present&&!strcmp(thread,bots[i].thread)) {
                previous=&bots[i];
                strcpy(replaced,previous->thread);
                previous->thread[0]=0;
                previous->revision++;
            }
        }
        if(strcmp(thread,b->thread)) {
            strcpy(b->thread,thread);
            b->revision++;
        }
    } else if (edit) {
        if (strcmp(thread,b->thread)) {
            pthread_mutex_unlock(&guard);
            return failure(conn,409,"绑定已更新，请刷新后再试");
        }
        b->settings = next;
    } else if(!strcmp(operation,"delete")) {
        b->present=0;
        b->revision++;
    } else if(!strcmp(operation,"pair")) {
        unsigned char entropy[6];
        if(!random_data(entropy,sizeof(entropy))) {
            pthread_mutex_unlock(&guard);
            return failure(conn,500,"暂时无法生成配对码");
        }
        for(int i=0;i<6;i++) snprintf(code+2*i,3,"%02x",entropy[i]);
        strcpy(b->pair,code);
        b->pair_expires=time(NULL)+600;
    } else {
        pthread_mutex_unlock(&guard);
        return failure(conn,404,"操作不存在");
    }
    int ok=save();
    if(!ok) {
        *b=before;
        if(previous) {strcpy(previous->thread,replaced);previous->revision--;}
    }
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&guard);
    if(!ok)return failure(conn,500,"无法保存机器人设置");
    if(*code) {
        json_object *result=json_object_new_object();
        string(result,"code",code);
        return response_json(conn,200,result);
    }
    return reply(conn,204,"application/json","",NULL,0);
}

static int open_chat(struct mg_connection *conn,const char *id) {
    char secret[257],auth[4096]="",url[256]="";
    time_t expires=0;
    pthread_mutex_lock(&guard);
    bot *b=find(id);
    if(b) {
        strcpy(secret,b->secret);
        if(b->token_expires>time(NULL)) strcpy(auth,b->auth);
    }
    pthread_mutex_unlock(&guard);
    if(!b)return failure(conn,404,"机器人已删除");
    for(int attempt=0;attempt<2;attempt++) {
        if(!*auth && !token(id,secret,auth,sizeof(auth),&expires))
            return failure(conn,503,"无法取得 QQ 授权，请检查机器人凭据或网络");
        json_object *body=json_object_new_object(), *reply=NULL;
        long status=qq_http(CHAT_API "/v2/generate_url_link",auth,id,body,&reply);
        json_object_put(body);
        const char *link=json_text(value(reply,"data"),"url");
        if(status==200 && link_valid(link))strcpy(url,link);
        if(reply)json_object_put(reply);
        if(status!=401)break;
        auth[0]=0;
    }
    if(!*url)return failure(conn,503,"QQ 暂未返回会话链接，请稍后重试");
    json_object *result=json_object_new_object();
    string(result,"url",url);
    return response_json(conn,200,result);
}

int qq_handle(struct mg_connection *conn,const char *path,const char *method) {
    if(!available) return failure(conn,503,"QQ 机器人管理暂不可用");
    if(!strcmp(path,"/api/qq/bots")&&!strcmp(method,"GET"))return list_bots(conn);
    if(strncmp(path,"/api/qq/bots/",13)||strcmp(method,"POST"))return failure(conn,404,"操作不存在");
    const char *operation=path+13;
    json_object *form=request_json(conn);
    if(!form)return failure(conn,400,"请求格式无效");
    const char *id=json_text(form,"id");
    int result;
    if(!id_valid(id))result=failure(conn,400,"请输入 QQ 机器人 AppID");
    else if(!strcmp(operation,"add"))result=add(conn,id,json_text(form,"key"));
    else if(!strcmp(operation,"chat"))result=open_chat(conn,id);
    else result=change(conn,operation,id,form);
    json_object_put(form);
    return result;
}
