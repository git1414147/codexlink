#define _GNU_SOURCE
#include "qq_wire.h"
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <pwd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <errno.h>
#include <unistd.h>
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
    int approval_decision, approval_session, interrupting;
    time_t pair_expires, token_expires;
    unsigned revision;
    struct job *head,*tail;
    int present, gateway, job, profile_busy, profile_verified;
    long long next_profile;
    char seen[16][192];
    unsigned next_seen;
} bot;

static bot bots[SLOTS];
static pthread_mutex_t guard=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed=PTHREAD_COND_INITIALIZER;
static int stopping, available;
static uint64_t deletion_revision;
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

static int settings_read(qq_settings *settings, json_object *form) {
    const char *model = json_text(form,"model"), *effort = json_text(form,"effort");
    const char *permission = json_text(form,"permission");
    const char *efforts[] = {"none","minimal","low","medium","high","xhigh","max","ultra",NULL};
    int effort_valid = !*effort;
    for (const char **item = efforts; *item; item++) if (!strcmp(*item,effort)) effort_valid = 1;
    if (strlen(model) >= sizeof(settings->model) ||
        strspn(model,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._:-") != strlen(model) ||
        !effort_valid) return 0;
    if (!json_object_is_type(value(form,"model"),json_type_string) ||
                    !json_object_is_type(value(form,"effort"),json_type_string)) return 0;
    if (!strcmp(permission,"deny")) settings->permission = QQ_DENY;
    else if (!strcmp(permission,"ask")) settings->permission = QQ_ASK;
    else if (!strcmp(permission,"allow")) settings->permission = QQ_ALLOW;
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

int qq_unbind_deleted_thread(const char *thread) {
    if (!qq_thread_id(thread)) return 1;
    pthread_mutex_lock(&guard);
    deletion_revision++;
    unsigned removed=0;
    for (int i=0;i<SLOTS;i++) {
        if (bots[i].present && !strcmp(bots[i].thread,thread)) {
            bots[i].thread[0]=0;
            bots[i].revision++;
            removed|=1U<<i;
        }
    }
    int ok=!removed || save();
    if (ok && removed) pthread_cond_broadcast(&changed);
    if (!ok) {
        for (int i=0;i<SLOTS;i++) {
            if (removed & (1U<<i)) {
                strcpy(bots[i].thread,thread);
                bots[i].revision--;
            }
        }
        fprintf(stderr,"Cannot save QQ unbinding after Codex thread deletion\n");
    }
    pthread_mutex_unlock(&guard);
    return ok;
}

static int token(const char *id,const char *secret,char *auth,size_t size,time_t *expires) {
    json_object *payload=json_object_new_object(), *response=NULL;
    string(payload,"appId",id);
    string(payload,"clientSecret",secret);
    long status=qq_http("POST",TOKEN_API,NULL,NULL,payload,&response);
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
        long status=qq_http("GET",CHAT_API "/users/@me",auth,b->id,NULL,&user);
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

static int send_payload(bot *b,const char *owner,const char *msg_id,json_object *payload,unsigned sequence) {
    char auth[4096], url[260], id[25];
    if(!owner_valid(owner)||!*msg_id||!credentials(b,auth)) return 0;
    pthread_mutex_lock(&guard);
    strcpy(id,b->id);
    pthread_mutex_unlock(&guard);
    snprintf(url,sizeof(url),CHAT_API "/v2/users/%s/messages",owner);
    if (sequence<=4) {
        string(payload,"msg_id",msg_id);
        json_object_object_add(payload,"msg_seq",json_object_new_int((int)sequence));
    }
    long reply=qq_http("POST",url,auth,id,payload,NULL);
    if(reply==401) {
        pthread_mutex_lock(&guard);
        b->token_expires=0;
        pthread_mutex_unlock(&guard);
        if(credentials(b,auth)) reply=qq_http("POST",url,auth,id,payload,NULL);
    }
    return reply>=200&&reply<300;
}

static int send_text_seq(bot *b,const char *owner,const char *msg_id,const char *message,unsigned sequence) {
    json_object *payload=json_object_new_object();
    string(payload,"content",message);
    json_object_object_add(payload,"msg_type",json_object_new_int(0));
    int ok=send_payload(b,owner,msg_id,payload,sequence);
    json_object_put(payload);
    return ok;
}

static int send_text(bot *b,const char *owner,const char *msg_id,const char *message) {
    return send_text_seq(b,owner,msg_id,message,1);
}

typedef struct job {
    struct job *next;
    long long question_until;
    char *response;
    char response_id[192], original_id[192];
    int cancelled, appended;
    bot *b;
    unsigned revision, sequence;
    qq_settings settings;
    char msg_id[QQ_MESSAGE_ID_SIZE], owner[100], thread[37];
    char outbox[128];
    int outbox_lock;
    char *message;
    json_object *attachments;
    json_object *ready_to_append;
    char image_target[QQ_MESSAGE_ID_SIZE];
    const char *simple_reply;
} job;

static int job_current(void *data) {
    const job *j=data;
    pthread_mutex_lock(&guard);
    int valid=j->b->present&&!stopping&&!j->cancelled&&!j->appended&&j->revision==j->b->revision;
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

static void approval_button(json_object *buttons,const char *id,const char *label,int style,const char *nonce) {
    json_object *button=json_object_new_object(),*render=json_object_new_object();
    json_object *action=json_tokener_parse("{\"type\":1,\"click_limit\":1,\"permission\":{\"type\":2}}");
    char data[48];
    snprintf(data,sizeof(data),"%s:%s",id,nonce);
    string(button,"id",id);
    string(render,"label",label);
    string(render,"visited_label","已选择");
    json_object_object_add(render,"style",json_object_new_int(style));
    string(action,"data",data);
    json_object_object_add(button,"render_data",render);
    json_object_object_add(button,"action",action);
    json_object_array_add(buttons,button);
}

static int send_approval(void *context, const char *description, int allow_session) {
    job *j = context;
    unsigned char bytes[6];
    char code[13], message[3600];
    if (!random_data(bytes,sizeof(bytes))) return 0;
    for (size_t i = 0; i < sizeof(bytes); i++) snprintf(code+i*2,3,"%02x",bytes[i]);
    pthread_mutex_lock(&guard);
    if (stopping || !j->b->present || j->revision != j->b->revision) {
        pthread_mutex_unlock(&guard);
        return 0;
    }
    j->b->approval_session=allow_session;
    strcpy(j->b->approval_code,code);
    j->b->approval_revision = j->revision;
    j->b->approval_decision = 0;
    pthread_mutex_unlock(&guard);
    snprintf(message,sizeof(message),"Codex 请求权限（90 秒内有效）\n%s",description);
    json_object *payload=json_tokener_parse("{\"msg_type\":2,\"markdown\":{},\"keyboard\":{\"content\":{\"rows\":[{\"buttons\":[]}]}}}");
    string(value(payload,"markdown"),"content",message);
    json_object *rows=value(value(value(payload,"keyboard"),"content"),"rows");
    json_object *buttons=value(json_object_array_get_idx(rows,0),"buttons");
    approval_button(buttons,"allow","允许一次",1,code);
    if (allow_session) approval_button(buttons,"session","本会话允许",0,code);
    approval_button(buttons,"deny","拒绝",2,code);
    int ok=send_payload(j->b,j->owner,j->msg_id,payload,++j->sequence);
    json_object_put(payload);
    if (ok) return 1;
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

static void dismiss_prompt(void *context) {
    job *j=context;
    pthread_mutex_lock(&guard);
    j->question_until=0;
    free(j->response);
    j->response=NULL;
    pthread_mutex_unlock(&guard);
}

static int prompt_user(void *context,const char *text) {
    job *j=context;
    pthread_mutex_lock(&guard);
    j->question_until=qq_monotime()+90000;
    pthread_mutex_unlock(&guard);
    if (job_current(j) && send_text_seq(j->b,j->owner,j->msg_id,text,++j->sequence)) return 1;
    dismiss_prompt(j);
    return 0;
}

static char *take_answer(void *context) {
    job *j=context;
    pthread_mutex_lock(&guard);
    char *text=j->response;
    if (text) {
        j->response=NULL;
        strcpy(j->msg_id,j->response_id);
        j->sequence=0;
    }
    pthread_mutex_unlock(&guard);
    return text;
}

static void progress(void *context,const char *text) {
    job *j=context;
    if (job_current(j)) send_text_seq(j->b,j->owner,j->msg_id,text,j->sequence<2 ? ++j->sequence : 5);
}

#define QQ_OUT_ROOT "/var/tmp/codexlink-qq-outbox"

static int clear_outbox(const char *path) {
    if (!rmdir(path) || errno==ENOENT) return 1;
    const char *const args[]={"/bin/rm","-rf","--one-file-system","--",path,NULL};
    return run(args,NULL,NULL,0,15)==0;
}

/* The path stays the same across QQ turns, but its contents belong to one job. */
static const char *reply_directory(void *context) {
    job *j=context;
    if (j->outbox[0]) return j->outbox;
    struct passwd *user=getpwnam("codex");
    struct stat st;
    if (!user || !qq_thread_id(j->thread) || (mkdir(QQ_OUT_ROOT,0711) && errno!=EEXIST) ||
        lstat(QQ_OUT_ROOT,&st) || !S_ISDIR(st.st_mode) || st.st_uid!=0 ||
        (st.st_mode&0022) || chmod(QQ_OUT_ROOT,0711)) return NULL;

    char lock_path[128], path[sizeof(j->outbox)];
    snprintf(lock_path,sizeof(lock_path),QQ_OUT_ROOT "/.%s.lock",j->thread);
    snprintf(path,sizeof(path),QQ_OUT_ROOT "/%s",j->thread);
    int fd=open(lock_path,O_CREAT|O_CLOEXEC|O_RDWR|O_NOFOLLOW,0600);
    if (fd<0) return NULL;
    if (flock(fd,LOCK_EX|LOCK_NB) || !clear_outbox(path) || mkdir(path,0700)) {
        close(fd);
        return NULL;
    }
    if (chown(path,user->pw_uid,user->pw_gid)) {
        rmdir(path);
        close(fd);
        return NULL;
    }
    j->outbox_lock=fd;
    strcpy(j->outbox,path);
    return j->outbox;
}

/* The waiting job owns its input until Codex accepts it into the active turn. */
static json_object *next_message(void *context,char id[QQ_MESSAGE_ID_SIZE],int allow_images) {
    job *j=context;
    pthread_mutex_lock(&guard);
    job *next=j->next;
    json_object *parts=NULL;
    if (next && next->ready_to_append && next->revision==j->revision && j->revision==j->b->revision &&
        !j->b->interrupting && !j->cancelled && !stopping &&
        (!next->attachments || (allow_images && !strcmp(next->image_target,j->original_id)))) {
        parts=json_object_get(next->ready_to_append);
        strcpy(id,next->msg_id);
    }
    pthread_mutex_unlock(&guard);
    return parts;
}

static void message_accepted(void *context,const char *id) {
    job *j=context;
    pthread_mutex_lock(&guard);
    job *next=j->next;
    if (next && !strcmp(id,next->msg_id)) {
        next->appended=1;
        j->next=next->next;
        if (j->b->tail==next) j->b->tail=j;
        strcpy(j->msg_id,id);
        j->sequence=0;
        pthread_cond_broadcast(&changed);
    }
    pthread_mutex_unlock(&guard);
}

static const struct qq_callbacks callbacks = {
    .current = job_current, .outbox = reply_directory, .ask = send_approval, .decision = read_approval, .clear = clear_approval,
    .prompt=prompt_user,.answer=take_answer,.dismiss=dismiss_prompt,.progress=progress,
    .next_message=next_message,.message_accepted=message_accepted
};

static json_object *message_parts(job *j,int *appendable) {
    json_object *parts=json_object_new_array();
    if (*j->message) {
        json_object *plain=json_object_new_object();
        string(plain,"type","text"); string(plain,"text",j->message);
        json_object_array_add(parts,plain);
    }
    size_t remaining=MAX_UPLOAD;
    size_t count=j->attachments ? json_object_array_length(j->attachments) : 0;
    for (size_t i=0;i<count;i++) {
        char key[NAME_MAX+34];
        if (!job_current(j) || !qq_download_attachment(json_object_array_get_idx(j->attachments,i),
                                                       key,sizeof(key),&remaining)) {
            for (size_t k=0;k<json_object_array_length(parts);k++) {
                const char *id=json_text(json_object_array_get_idx(parts,k),"id");
                if (!*id) continue;
                char path[PATH_MAX];
                snprintf(path,sizeof(path),CODEX_ATTACHMENT_DIRECTORY "/%s",id);
                unlink(path);
                *strrchr(path,'/')=0;
                rmdir(path);
            }
            json_object_put(parts);
            return NULL;
        }
        if (*appendable) {
            char path[PATH_MAX];
            int image;
            *appendable=codex_attachment_path(key,path,sizeof(path),&image) && image;
        }
        json_object *part=json_object_new_object();
        string(part,"type","attachment"); string(part,"id",key);
        json_object_array_add(parts,part);
    }
    return parts;
}

static int send_documents(job *j,const char *path,int *sent) {
    DIR *dir=opendir(path);
    if (!dir) return 0;
    char auth[4096],url[260];
    snprintf(url,sizeof(url),CHAT_API "/v2/users/%s/files",j->owner);
    struct dirent *entry;
    int ok=1;
    while ((entry=readdir(dir))) {
        if (entry->d_name[0]=='.') continue;
        if (!job_current(j) || *sent>=3) { ok=0; break; }
        int fd=openat(dirfd(dir),entry->d_name,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
        json_object *upload=NULL;
        if (fd>=0) {
            if (credentials(j->b,auth)) upload=qq_upload_file(url,auth,j->b->id,entry->d_name,fd);
            close(fd);
        }
        if (!upload) { ok=0; continue; }
        json_object *payload=json_object_new_object(), *media=json_object_new_object();
        string(media,"file_info",json_text(upload,"file_info"));
        json_object_object_add(payload,"media",media);
        json_object_object_add(payload,"msg_type",json_object_new_int(7));
        if (job_current(j) && send_payload(j->b,j->owner,j->msg_id,payload,++j->sequence)) (*sent)++;
        else ok=0;
        json_object_put(payload);
        json_object_put(upload);
    }
    closedir(dir);
    return ok;
}

static void *handle_job(void *data) {
    job *j=data;
    char *reply=NULL;
    int completed=0, sent=0;
    j->outbox_lock=-1;
    /* Download while earlier jobs are running, but enter Codex in arrival order. */
    int appendable=1;
    json_object *parts=job_current(j) ? message_parts(j,&appendable) : NULL;
    pthread_mutex_lock(&guard);
    if (appendable) j->ready_to_append=parts;
    while (j->b->head!=j && !j->appended) pthread_cond_wait(&changed,&guard);
    j->ready_to_append=NULL;
    pthread_mutex_unlock(&guard);
    if (j->appended) goto release;
    if (job_current(j)) {
        if (!parts) j->simple_reply="QQ 附件下载失败或超过 64 MiB，请重新发送。";
        else {
            const char *message_id=j->original_id;
            while (parts && job_current(j)) {
                json_object *next=NULL;
                free(reply);
                completed=0;
                reply=qq_codex_reply(j->thread,parts,message_id,&completed,&next,&j->settings,&callbacks,j);
                message_id=NULL;
                json_object_put(parts);
                parts=next;
            }
        }
    }
    if(job_current(j)) {
        int saved=0;
        int shared=!completed || (j->outbox[0] && qq_publish_shared_files(j->outbox,&saved));
        int delivered=!completed || (j->outbox[0] && send_documents(j,j->outbox,&sent));
        const char *text=j->simple_reply ? j->simple_reply : reply ? reply :
            (sent || saved) ? "" : "暂时无法收到 Codex 回复，请稍后重试。";
        char share_status[192]="", delivery_status[160]="", report[4096];
        if (!shared)
            snprintf(share_status,sizeof(share_status),"有文件未存入「文件分享 → QQ分享」（已保存 %d 个）。请检查文件大小和同名文件。\n",saved);
        else if (saved && !*text)
            snprintf(share_status,sizeof(share_status),"已保存 %d 个文件到「文件分享 → QQ分享」。",saved);
        if (!delivered)
            snprintf(delivery_status,sizeof(delivery_status),"有附件未送达（已发 %d 个）。请检查文件大小或分次发送。\n",sent);
        if (*share_status || *delivery_status) {
            snprintf(report,sizeof(report),"%s%s%s",share_status,delivery_status,text);
            text=report;
        }
        if (*text && job_current(j) && !send_text_seq(j->b,j->owner,j->msg_id,text,++j->sequence))
            fprintf(stderr,"QQ passive response not delivered for app %s\n",j->b->id);
    }
    if (j->outbox_lock>=0) {
        if (!clear_outbox(j->outbox)) fprintf(stderr,"Cannot clean QQ outbox for thread %s\n",j->thread);
        close(j->outbox_lock);
    }
    dismiss_prompt(j);
release:
    json_object_put(parts);
    json_object_put(j->attachments);
    pthread_mutex_lock(&guard);
    if (!j->appended) {
        j->b->head=j->next;
        if (!j->next) j->b->tail=NULL;
        j->b->approval_code[0]=0;
        j->b->approval_decision=0;
    }
    j->b->job--;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&guard);
    free(reply);
    free(j->message);
    free(j);
    return NULL;
}

static void interaction(bot *b,json_object *event,const char *auth) {
    const char *id=json_text(event,"id"), *owner=json_text(event,"user_openid");
    if (!*owner) owner=json_text(value(event,"author"),"user_openid");
    if (!*owner) owner=json_text(event,"member_openid");
    if (!owner_valid(id)) return;
    const char *data=json_text(value(value(event,"data"),"resolved"),"button_data");
    const char *nonce=strchr(data,':');
    int decision=0;
    if (!strncmp(data,"allow:",6)) decision=1;
    if (!strncmp(data,"session:",8)) decision=2;
    if (!strncmp(data,"deny:",5)) decision=-1;
    pthread_mutex_lock(&guard);
    int accepted=decision && nonce && strlen(nonce+1)==12 && owner_valid(owner) &&
        !*json_text(event,"group_openid") && b->present && b->job &&
        !strcmp(b->owner,owner) && b->revision==b->approval_revision &&
        !b->approval_decision && (decision!=2 || b->approval_session) &&
        b->approval_code[0] && constant_equal(nonce+1,b->approval_code,12);
    if (accepted) b->approval_decision=decision;
    pthread_mutex_unlock(&guard);
    char url[256];
    snprintf(url,sizeof(url),CHAT_API "/interactions/%s",id);
    json_object *body=json_object_new_object();
    json_object_object_add(body,"code",json_object_new_int(accepted ? 0 : 1));
    qq_http("PUT",url,auth,b->id,body,NULL);
    json_object_put(body);
}

static void *stop_job(void *context) {
    job *j=context;
    int status=qq_interrupt(j->thread,job_current,j);
    pthread_mutex_lock(&guard);
    job *head=j->b->head;
    if (status>=0 && head && head->revision==j->revision && !strcmp(head->original_id,j->original_id)) {
        if (head->question_until && !status) status=2;
        head->cancelled=1;
        head->question_until=0;
    }
    pthread_mutex_unlock(&guard);
    if (job_current(j)) send_text(j->b,j->owner,j->msg_id,status==2 ? "已停止等待回答。" : status>0 ? "已请求停止当前回合。" :
        status==0 ? "当前没有运行中的回合。" : "未能确认停止，请检查会话状态。");
    pthread_mutex_lock(&guard);
    j->b->interrupting=0;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&guard);
    free(j);
    return NULL;
}

static void incoming(bot *b,json_object *data) {
    json_object *author=value(data,"author");
    const char *owner=json_text(author,"user_openid"),*id=json_text(data,"id"),*msg=json_text(data,"content");
    if(!owner_valid(owner)||!*id||strlen(id)>=192||json_object_get_boolean(value(author,"bot"))) return;
    json_object *attachments=value(data,"attachments");
    size_t count=json_object_is_type(attachments,json_type_array) ? json_object_array_length(attachments) : 0;
    const char *plain=msg+strspn(msg," \r\n\t");
    pthread_mutex_lock(&guard);
    if(!b->present||stopping) { pthread_mutex_unlock(&guard); return; }
    for(unsigned i=0;i<16;i++) if(!strcmp(b->seen[i],id)) { pthread_mutex_unlock(&guard); return; }
    strcpy(b->seen[(b->next_seen++)%16],id);
    const char *reply=NULL;
    size_t n=strcspn(plain," \r\n\t");
    int bare=!plain[n+strspn(plain+n," \r\n\t")];
    int stop=bare && n==5 && !strncasecmp(plain,"/stop",5);
    if (bare && n==5 && !strncasecmp(plain,"/ping",5)) reply="pong";
    else if (*plain=='/' && n>1 && !memchr(plain+1,'/',n-1) && !stop) reply="未知命令。可用 /ping 和 /stop。";
    else if(bare && n==12 && !count && b->pair_expires>time(NULL) && b->pair[0] &&
            constant_equal(plain,b->pair,12)) {
            bot before=*b;
            strcpy(b->owner,owner);
            b->pair[0]=0;
            b->pair_expires=0;
            b->revision++;
            if(save()) reply="私聊已配对。请在 CodexLink 网页把这个机器人绑定到一个对话。";
            else { *b=before; reply="暂时无法保存配对。"; }
    } else if(!b->thread[0]) reply="当前没有绑定 Codex 对话，请在网页中绑定。";
    else if(!b->owner[0]||strcmp(b->owner,owner)) reply="此机器人尚未授权你的私聊，请在网页获取配对码。";
    else if(count>CODEX_ATTACHMENT_COUNT) reply="单条最多发送 8 个附件。";
    else if(!*plain && !count) reply="请发送文字、图片或文件。";
    else if(strlen(plain)>12000) reply="消息过长，请缩短后重试。";
    if (stop && !reply && !b->interrupting) {
        job *j=calloc(1,sizeof(*j));
        if (j) {
            j->b=b; j->revision=b->revision;
            if (b->head) strcpy(j->original_id,b->head->original_id);
            strcpy(j->owner,owner); strcpy(j->thread,b->thread); strcpy(j->msg_id,id);
            pthread_t worker;
            if (!pthread_create(&worker,NULL,stop_job,j)) {
                b->interrupting=1;
                pthread_detach(worker);
                pthread_mutex_unlock(&guard);
                return;
            }
            free(j);
        }
        reply="暂时无法停止，请重试。";
    } else if (stop && !reply) reply="正在请求停止。";
    if (!stop && !reply && !count && b->head && b->head->revision==b->revision &&
        b->head->question_until>qq_monotime() && !b->head->response) {
        b->head->response=strdup(plain);
        if (b->head->response) {
            strcpy(b->head->response_id,id);
            b->head->question_until=0;
            pthread_mutex_unlock(&guard);
            return;
        }
        reply="暂时无法保存回答，请重试。";
    }
    if (!reply && b->job>=5) reply="队列已满，请等一条消息处理完成后再发。";
    if (reply) {
        pthread_mutex_unlock(&guard);
        send_text(b,owner,id,reply);
        return;
    }
    job *j=calloc(1,sizeof(*j));
    if (j) {
        j->b=b; j->revision=b->revision; j->settings=b->settings;
        strcpy(j->original_id,id);
        strcpy(j->thread,b->thread); strcpy(j->owner,owner); strcpy(j->msg_id,id);
        j->message=strdup(plain);
        if (count) {
            j->attachments=json_object_get(attachments);
            if (b->head) strcpy(j->image_target,b->head->original_id);
        }
        pthread_t worker;
        if (j->message && !pthread_create(&worker,NULL,handle_job,j)) {
            if (b->tail) b->tail->next=j; else b->head=j;
            b->tail=j;
            b->job++;
            pthread_detach(worker);
            pthread_mutex_unlock(&guard);
            return;
        }
        json_object_put(j->attachments); free(j->message); free(j);
    }
    pthread_mutex_unlock(&guard);
    send_text(b,owner,id,"暂时无法加入队列，请重试。");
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
        long result=qq_http("GET",CHAT_API "/gateway",auth,b->id,NULL,&reply);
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
                    json_object_object_add(identify,"intents",json_object_new_int((1<<25)|(1<<26)));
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
                else if(!strcmp(kind,"INTERACTION_CREATE")) interaction(b,payload,auth);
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
    if (access(file_path,F_OK)<0) {
        available = errno==ENOENT;
        return;
    }
    json_object *list=json_object_from_file(file_path);
    if(!json_object_is_type(list,json_type_array)) {
        json_object_put(list);
        fprintf(stderr,"Cannot read QQ bot configuration\n");
        return;
    }
    available=1;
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
        if (!settings_read(&b->settings,obj)) b->settings.permission = QQ_DENY;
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
        for(int i=0;i<SLOTS;i++) wait|=bots[i].gateway|bots[i].job|bots[i].interrupting|bots[i].profile_busy;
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
    for(int i=0;i<SLOTS;i++) if(!bots[i].present&&!bots[i].gateway&&!bots[i].job&&!bots[i].interrupting&&!bots[i].profile_busy) {slot=&bots[i];break;}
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
    if (edit && (!qq_thread_id(thread) || !settings_read(&next,form) || !qq_codex_settings_valid(&next)))
        return failure(conn,400,"模型、推理强度或权限选项无效");
    uint64_t validated_revision=0;
    if (bind) {
        pthread_mutex_lock(&guard);
        validated_revision=deletion_revision;
        pthread_mutex_unlock(&guard);
        if (!json_object_is_type(thread_field,json_type_string) || (*thread &&
            (!qq_thread_id(thread) || !qq_thread_exists(thread))))
            return failure(conn,400,"找不到该 Codex 对话");
    }
    pthread_mutex_lock(&guard);
    if (bind && *thread && validated_revision!=deletion_revision) {
        pthread_mutex_unlock(&guard);
        return failure(conn,409,"对话列表已更新，请刷新后重试");
    }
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
        long status=qq_http("POST",CHAT_API "/v2/generate_url_link",auth,id,body,&reply);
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
