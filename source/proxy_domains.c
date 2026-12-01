#define _GNU_SOURCE
#include "site.h"
#include <ctype.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_DOMAINS 128
#define DOMAIN_FILE "/var/lib/mihomo/codexlink-domains.yaml"
#define DAEMON_CONFIG "/etc/mihomo/config.yaml"

static pthread_mutex_t guard=PTHREAD_MUTEX_INITIALIZER;

static int normalize(const char *text,char out[254]) {
    size_t n=strlen(text);
    if(n<3||n>253||!strchr(text,'.')) return 0;
    int label=0, literal=0, suffix_has_letter=0;
    for(size_t i=0;i<n;i++) {
        unsigned char c=(unsigned char)text[i];
        if(c=='.') {
            if(!label||out[i-1]=='-')return 0;
            label=0; suffix_has_letter=0; out[i]='.'; continue;
        }
        if(!(c>='a'&&c<='z')&&!(c>='A'&&c<='Z')&&!(c>='0'&&c<='9')&&c!='-'&&c!='*'&&c!='?')return 0;
        if((!label&&c=='-')||++label>63)return 0;
        if(c!='*'&&c!='?'&&c!='-') literal=1;
        if(isalpha(c)) suffix_has_letter=1;
        out[i]=(char)tolower(c);
    }
    if(!label||out[n-1]=='-'||!literal||!suffix_has_letter)return 0;
    out[n]=0;
    return 1;
}

static int location(char path[PATH_MAX]) {
    if(fixture_mode)return state_path(path,PATH_MAX,"proxy-domains.yaml");
    strcpy(path,DOMAIN_FILE);
    return 1;
}

static int load(const char *path,char domains[MAX_DOMAINS][254]) {
    FILE *file=fopen(path,"r");
    if(!file)return errno==ENOENT?0:-1;
    int count=0;
    char line[310];
    while(fgets(line,sizeof(line),file)) {
        char *field=strchr(line,',');
        if(!field)continue;
        char *end=strchr(++field,'\'');
        if(!end||count>=MAX_DOMAINS) { fclose(file);return -1; }
        *end=0;
        if(!normalize(field,domains[count])) { fclose(file);return -1; }
        count++;
    }
    fclose(file);
    return count;
}

static int write_file(const char *path,const char *data,size_t size) {
    char local[PATH_MAX+16];
    if(snprintf(local,sizeof(local),"%s.XXXXXX",path)>=(int)sizeof(local))return 0;
    int fd=mkostemp(local,O_CLOEXEC);
    if(fd<0)return 0;
    struct stat c;
    int ok=fixture_mode || (stat(DAEMON_CONFIG,&c)==0&&fchown(fd,0,c.st_gid)==0&&fchmod(fd,0640)==0);
    size_t offset=0;
    while(ok&&offset<size) {
        ssize_t n=write(fd,data+offset,size-offset);
        if(n<0&&errno==EINTR)continue;
        if(n<=0) {ok=0;break;}
        offset+=(size_t)n;
    }
    if(close(fd)<0)ok=0;
    if(ok)ok=rename(local,path)==0;
    if(!ok)unlink(local);
    return ok;
}

static int save(const char *path,char rules[MAX_DOMAINS][254],int n) {
    size_t length=0;
    char *text=NULL;
    FILE *out=open_memstream(&text,&length);
    if(!out)return 0;
    fputs(n?"payload:\n":"payload: []\n",out);
    for(int i=0;i<n;i++)
        fprintf(out,"  - '%s,%s'\n",strpbrk(rules[i],"*?")?"DOMAIN-WILDCARD":"DOMAIN",rules[i]);
    int ok=fclose(out)==0&&write_file(path,text,length);
    free(text);
    return ok;
}

static size_t discard(char *data,size_t size,size_t count,void *context) {
    (void)data;(void)context;return size*count;
}

static int apply(void) {
    if(fixture_mode)return 1;
    CURL *curl=curl_easy_init();
    if(!curl)return 0;
    curl_easy_setopt(curl,CURLOPT_UNIX_SOCKET_PATH,"/run/mihomo/controller.sock");
    curl_easy_setopt(curl,CURLOPT_URL,"http://localhost/providers/rules/codexlink-domains");
    curl_easy_setopt(curl,CURLOPT_CUSTOMREQUEST,"PUT");
    curl_easy_setopt(curl,CURLOPT_PROXY,"");
    curl_easy_setopt(curl,CURLOPT_NOSIGNAL,1L);
    curl_easy_setopt(curl,CURLOPT_TIMEOUT_MS,3000L);
    curl_easy_setopt(curl,CURLOPT_WRITEFUNCTION,discard);
    long status=0;
    if(curl_easy_perform(curl)==CURLE_OK)curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status);
    curl_easy_cleanup(curl);
    return status==204;
}

int proxy_domains(struct mg_connection *conn,const char *path,const char *method) {
    int get=!strcmp(method,"GET")&&!strcmp(path,"/api/proxy/domains");
    int add=!strcmp(method,"POST")&&!strcmp(path,"/api/proxy/domains/add");
    int remove=!strcmp(method,"POST")&&!strcmp(path,"/api/proxy/domains/delete");
    if(!get&&!add&&!remove)return failure(conn,404,"操作不存在");
    char requested[254],file[PATH_MAX];
    if(!location(file))return failure(conn,500,"找不到规则配置位置");
    if(!get) {
        json_object *form=request_json(conn);
        int valid=form&&normalize(json_text(form,"domain"),requested);
        if(form)json_object_put(form);
        if(!valid)return failure(conn,400,"请输入域名或通配符规则，例如 example.com 或 *.example.com");
    }
    pthread_mutex_lock(&guard);
    char (*rules)[254]=calloc(MAX_DOMAINS,254);
    int count=rules?load(file,rules):-1;
    int result=204;
    json_object *data=NULL;
    if(count<0)result=500;
    else if(get){
        data=json_object_new_object();
        json_object *array=json_object_new_array();
        for(int i=0;i<count;i++)json_object_array_add(array,json_object_new_string(rules[i]));
        json_object_object_add(data,"domains",array);
        result=200;
    }else{
        int found=-1;
        for(int i=0;i<count;i++)if(!strcmp(rules[i],requested)){found=i;break;}
        if(add&&found>=0)result=409;
        else if(add&&count>=MAX_DOMAINS)result=429;
        else if(remove&&found<0)result=404;
        else{
            int old_count=count;
            if(add)strcpy(rules[count++],requested);
            else {
                memmove(rules+found,rules+found+1,(size_t)(count-found-1)*sizeof(rules[0]));
                count--;
            }
            if(!save(file,rules,count))result=500;
            else if(!apply()) {
                if(remove) {
                    memmove(rules+found+1,rules+found,(size_t)(count-found)*sizeof(rules[0]));
                    strcpy(rules[found],requested);
                }
                if(save(file,rules,old_count))apply();
                result=503;
            }
        }
    }
    free(rules);
    pthread_mutex_unlock(&guard);
    if(result==200)return response_json(conn,200,data);
    if(result==204)return reply(conn,204,"application/json","",NULL,0);
    return failure(conn,result,result==409?"此域名规则已存在":result==404?"未找到域名规则":
        result==429?"域名规则数量已满":result==503?"Mihomo 没有接受新规则，已恢复原设置":"无法保存代理域名规则");
}
