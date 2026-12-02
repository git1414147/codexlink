#define _GNU_SOURCE
#include "qq_wire.h"
#include <pthread.h>
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int (*encode64)(unsigned char *, const unsigned char *, int);
static unsigned char *(*sha1)(const unsigned char *, size_t, unsigned char *);

long long qq_monotime(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

int qq_wire_init(void) {
    void *openssl = dlopen("libcrypto.so.1.1", RTLD_NOW | RTLD_LOCAL);
    if (!openssl) return 0;
    encode64 = dlsym(openssl, "EVP_EncodeBlock");
    sha1 = dlsym(openssl, "SHA1");
    return encode64 && sha1 && curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
}

static CURL *easy(const char *url) {
    CURL *curl = curl_easy_init();
    if (!curl) return NULL;
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_PROXY, "");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 6000L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 12000L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "CodexLink/1.0");
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
    return curl;
}

struct output {
    char *data;
    size_t size;
};

static size_t collect(char *data, size_t size, size_t count, void *opaque) {
    struct output *out = opaque;
    if (size && count > SIZE_MAX / size) return 0;
    size_t bytes = size * count;
    if (bytes > 131072 - out->size) return 0;
    char *buffer = realloc(out->data, out->size + bytes + 1);
    if (!buffer) return 0;
    out->data = buffer;
    memcpy(buffer + out->size, data, bytes);
    out->size += bytes;
    buffer[out->size] = 0;
    return bytes;
}

long qq_http(const char *method,const char *url,const char *authorization,const char *app_id,json_object *message,json_object **response) {
    if (response) *response = NULL;
    CURL *curl = easy(url);
    if (!curl) return 0;
    struct curl_slist *headers = NULL;
    char auth[4096];
    if (authorization && *authorization && snprintf(auth, sizeof(auth), "Authorization: %s", authorization) < (int)sizeof(auth))
        headers = curl_slist_append(headers, auth);
    char app[80];
    if (app_id && *app_id && snprintf(app,sizeof(app),"X-Union-Appid: %s",app_id)<(int)sizeof(app)) {
        struct curl_slist *list = curl_slist_append(headers, app);
        if (!list) { curl_slist_free_all(headers); curl_easy_cleanup(curl); return 0; }
        headers = list;
    }
    if (message) {
        struct curl_slist *list = curl_slist_append(headers, "Content-Type: application/json");
        if (!list) { curl_slist_free_all(headers); curl_easy_cleanup(curl); return 0; }
        headers = list;
        const char *serialized = json_object_to_json_string_ext(message, JSON_C_TO_STRING_PLAIN);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, serialized);
    }
    curl_easy_setopt(curl,CURLOPT_CUSTOMREQUEST,method);
    struct output buffer = {0};
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, collect);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buffer);
    long status = 0;
    if (curl_easy_perform(curl) == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        if (response && buffer.data) *response = json_tokener_parse(buffer.data);
    }
    free(buffer.data);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return status;
}

static int io(qq_wire *wire, void *memory, size_t bytes, int write, long long deadline, int idle) {
    char *cursor = memory;
    int used = 0;
    while (bytes) {
        size_t n = 0;
        if (wire->tls) {
            CURLcode error = write ? curl_easy_send(wire->tls, cursor, bytes, &n) :
                                     curl_easy_recv(wire->tls, cursor, bytes, &n);
            if (error != CURLE_OK && error != CURLE_AGAIN) return -1;
            if (error == CURLE_OK && !n) return -1;
        } else {
            ssize_t result = write ? send(wire->fd, cursor, bytes, MSG_NOSIGNAL | MSG_DONTWAIT) :
                                     recv(wire->fd, cursor, bytes, MSG_DONTWAIT);
            if (result > 0) n = (size_t)result;
            else if (result == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) return -1;
        }
        if (n) {
            used = 1;
            cursor += n;
            bytes -= n;
            if (idle) { deadline = qq_monotime() + 10000; idle = 0; }
            continue;
        }
        long long left = deadline - qq_monotime();
        if (left <= 0) return idle && !used ? 0 : -1;
        struct pollfd event = {.fd = wire->fd, .events = write ? POLLOUT : POLLIN};
        int ready = poll(&event, 1, (int)left);
        if (!ready) return idle && !used ? 0 : -1;
        if (ready < 0 && errno != EINTR) return -1;
    }
    return 1;
}

void qq_wire_close(qq_wire *wire) {
    if (wire->tls) curl_easy_cleanup(wire->tls);
    else if (wire->fd >= 0) close(wire->fd);
    wire->tls = NULL;
    wire->fd = -1;
}

static int upgrade(qq_wire *wire, const char *host, const char *path, const char *authorization) {
    unsigned char entropy[16], key[32], digest[20], expected[40];
    if (!random_data(entropy, sizeof(entropy)) || encode64(key, entropy, sizeof(entropy)) != 24) return 0;
    char input[80];
    snprintf(input, sizeof(input), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    if (!sha1((const unsigned char *)input, strlen(input), digest) || encode64(expected, digest, sizeof(digest)) != 28)
        return 0;
    char request[8192];
    int len = snprintf(request, sizeof(request), "GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: %s\r\n%s%s%s\r\n",
        path, host, key, authorization ? "Authorization: " : "", authorization ? authorization : "",
        authorization ? "\r\n" : "");
    long long until = qq_monotime() + 7000;
    if (len <= 0 || len >= (int)sizeof(request) || io(wire, request, len, 1, until, 0) < 1) return 0;
    char response[8192];
    for (size_t i = 0; i < sizeof(response)-1; i++) {
        if (io(wire, response+i, 1, 0, until, 0) < 1) return 0;
        if (i < 3 || memcmp(response+i-3, "\r\n\r\n", 4)) continue;
        response[i+1] = 0;
        if (i < 13 || strncmp(response, "HTTP/1.1 101 ", 13)) return 0;
        char *state, *line = strtok_r(response, "\r\n", &state);
        for (; line; line = strtok_r(NULL, "\r\n", &state)) {
            if (strncasecmp(line, "Sec-WebSocket-Accept:", 21)) continue;
            line += 21;
            while (*line == ' ' || *line == '\t') line++;
            return !strcmp(line, (char *)expected);
        }
        return 0;
    }
    return 0;
}

int qq_wire_open_app(qq_wire *wire) {
    *wire = (qq_wire){.fd = -1};
    const char *path = "/run/codexlink-codex/app-server.sock";
    struct stat info;
    struct passwd record, *account = NULL;
    char buffer[4096];
    if (getpwnam_r("codex", &record, buffer, sizeof(buffer), &account) != 0 || !account ||
        stat(path, &info) != 0 || !S_ISSOCK(info.st_mode) || info.st_uid != account->pw_uid) return 0;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strcpy(addr.sun_path, path);
    wire->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (wire->fd < 0) return 0;
    if (connect(wire->fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || !upgrade(wire, "localhost", "/", NULL)) {
        qq_wire_close(wire);
        return 0;
    }
    return 1;
}

int qq_wire_open_gateway(qq_wire *wire, const char *gateway, const char *authorization) {
    *wire = (qq_wire){.fd = -1};
    if (strncmp(gateway,"wss://",6)) return 0;
    const char *hostname = gateway+6, *slash = strchr(hostname, '/');
    size_t length = slash ? (size_t)(slash-hostname) : strlen(hostname);
    if (length <= 7 || length >= 150 || strncasecmp(hostname+length-7,".qq.com",7)) return 0;
    for (size_t i=0;i<length;i++)
        if (!isalnum((unsigned char)hostname[i]) && hostname[i]!='.' && hostname[i]!='-') return 0;
    const char *path = slash ? slash : "/";
    if (strlen(path) > 1024) return 0;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) if (*p < 33 || *p > 126 || *p == '#') return 0;
    char host[151], url[180];
    memcpy(host, hostname, length); host[length] = 0;
    snprintf(url, sizeof(url), "https://%s/", host);
    wire->tls = easy(url);
    if (!wire->tls) return 0;
    curl_easy_setopt(wire->tls, CURLOPT_CONNECT_ONLY, 1L);
    curl_socket_t fd = CURL_SOCKET_BAD;
    if (curl_easy_perform(wire->tls) == CURLE_OK &&
        curl_easy_getinfo(wire->tls, CURLINFO_ACTIVESOCKET, &fd) == CURLE_OK && fd != CURL_SOCKET_BAD) {
        wire->fd = fd;
        if (upgrade(wire, host, path, authorization)) return 1;
    }
    qq_wire_close(wire);
    return 0;
}

static int frame(qq_wire *wire, unsigned op, const char *bytes, size_t size) {
    unsigned char head[14], buffer[8192];
    size_t n = 2;
    head[0] = 128 | op;
    if (size < 126) head[1] = 128 | (unsigned char)size;
    else if (size <= 65535) {
        head[1] = 254;
        head[2] = (unsigned char)(size>>8); head[3] = (unsigned char)size;
        n = 4;
    } else {
        head[1] = 255; n = 10;
        for (int i = 0; i < 8; i++) head[2+i] = (unsigned char)((uint64_t)size >> (56-i*8));
    }
    if (!random_data(head+n, 4)) return 0;
    long long until = qq_monotime()+8000;
    if (io(wire, head, n+4, 1, until, 0) < 1) return 0;
    for (size_t offset=0; offset<size;) {
        size_t count = size-offset < sizeof(buffer) ? size-offset : sizeof(buffer);
        for (size_t i=0; i<count; i++) buffer[i] = (unsigned char)bytes[offset+i] ^ head[n+((offset+i)&3)];
        if (io(wire,buffer,count,1,until,0) < 1) return 0;
        offset += count;
    }
    return 1;
}

int qq_wire_send(qq_wire *wire, json_object *body) {
    const char *msg = json_object_to_json_string_ext(body, JSON_C_TO_STRING_PLAIN);
    return frame(wire, 1, msg, strlen(msg));
}

int qq_wire_read(qq_wire *wire, json_object **body, int idle_ms, size_t limit) {
    *body = NULL;
    char *text = NULL;
    size_t total = 0;
    long long idle_until = qq_monotime() + idle_ms, active_until = 0;
    int in_message = 0;
    for (;;) {
        unsigned char h[2], length[8];
        long long deadline = in_message ? active_until : idle_until;
        int result = io(wire, h, 2, 0, deadline, !in_message);
        if (result < 1) { free(text); return result; }
        deadline = qq_monotime()+10000;
        if ((h[0]&0x70) || (h[1]&128)) break;
        unsigned op = h[0]&15, fin = h[0]>>7;
        uint64_t size=h[1]&127;
        if (size >= 126) {
            size_t n=size==126?2:8;
            if (io(wire,length,n,0,deadline,0)<1) break;
            size=0;
            for (size_t i=0;i<n;i++) size=size<<8|length[i];
        }
        if (op >= 8) {
            char control[125];
            if (!fin || size>125 || io(wire,control,(size_t)size,0,deadline,0)<1 || op==8) break;
            if (op==9 && !frame(wire,10,control,(size_t)size)) break;
            if (op!=9 && op!=10) break;
            continue;
        }
        if ((in_message ? op!=0 : op!=1) || size>limit-total) break;
        if (!in_message) active_until = qq_monotime()+10000;
        char *grown = realloc(text,total+(size_t)size+1);
        if (!grown) break;
        text=grown;
        if (io(wire,text+total,(size_t)size,0,active_until,0)<1) break;
        total+=(size_t)size;
        if (fin) {
            text[total]=0;
            *body=json_tokener_parse(text);
            free(text);
            return *body && json_object_is_type(*body,json_type_object) ? 1 : -1;
        }
        in_message=1;
    }
    free(text);
    return -1;
}

int qq_thread_id(const char *id) {
    if (strlen(id)!=36) return 0;
    for (int i=0;i<36;i++)
        if (i==8||i==13||i==18||i==23) { if (id[i]!='-') return 0; }
        else if (!isxdigit((unsigned char)id[i])) return 0;
    return 1;
}

struct download {
    const char *url;
    size_t available, written;
    int fd;
};

static size_t save_chunk(char *data,size_t size,size_t count,void *opaque) {
    struct download *d=opaque;
    if (size && count>(d->available-d->written)/size) return 0;
    size_t bytes=size*count, pos=0;
    while (pos<bytes) {
        ssize_t n=write(d->fd,data+pos,bytes-pos);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) return 0;
        pos+=n;
    }
    d->written+=bytes;
    return bytes;
}

static int download_to(int fd,void *context) {
    struct download *d=context;
    CURL *curl=easy(d->url);
    if (!curl) return 502;
    d->fd=fd;
    curl_easy_setopt(curl,CURLOPT_TIMEOUT_MS,90000L);
    curl_easy_setopt(curl,CURLOPT_FAILONERROR,1L);
    curl_easy_setopt(curl,CURLOPT_MAXFILESIZE_LARGE,(curl_off_t)d->available);
    curl_easy_setopt(curl,CURLOPT_WRITEFUNCTION,save_chunk);
    curl_easy_setopt(curl,CURLOPT_WRITEDATA,d);
    long status=0;
    CURLcode result=curl_easy_perform(curl);
    curl_easy_getinfo(curl,CURLINFO_RESPONSE_CODE,&status);
    curl_easy_cleanup(curl);
    return result==CURLE_OK && status==200 ? 0 : 502;
}

int qq_download_attachment(json_object *meta,char *key,size_t capacity,size_t *remaining) {
    const char *raw=json_text(meta,"url"), *name=json_text(meta,"filename");
    if (!*name) name=json_text(meta,"file_name");
    const char *type=json_text(meta,"content_type");
    const char *ext=!strcasecmp(type,"image/jpeg") ? ".jpg" : !strcasecmp(type,"image/png") ? ".png" :
        !strcasecmp(type,"image/gif") ? ".gif" : !strcasecmp(type,"image/webp") ? ".webp" : NULL;
    char image_name[NAME_MAX+1];
    if (ext && (!*name || !strchr(name,'.'))) {
        if (snprintf(image_name,sizeof(image_name),"%s%s",*name ? name : "image",ext)>=(int)sizeof(image_name)) return 0;
        name=image_name;
    }
    if (!*name) name="attachment.bin";
    if (!strncasecmp(raw,"http://",7)) raw+=7;
    char url[8192];
    if (!*raw || snprintf(url,sizeof(url),"%s%s",!strncasecmp(raw,"https://",8) ? "" :
        !strncmp(raw,"//",2) ? "https:" : "https://",raw)>=(int)sizeof(url)) return 0;
    /* QQ may omit the scheme. Validate the entire authority before passing it to curl. */
    const char *host=url+8;
    size_t n=strcspn(host,"/");
    if (!host[n] || n!=strspn(host,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-")) return 0;
    const char *suffixes[]={".qq.com",".qq.com.cn",".qpic.cn",".gtimg.cn",".gtimg.com",".qlogo.cn"};
    for (size_t i=0;i<sizeof(suffixes)/sizeof(*suffixes);i++) {
        size_t len=strlen(suffixes[i]);
        if (n<=len || strncasecmp(host+n-len,suffixes[i],len)) continue;
        struct download d={.url=url,.available=*remaining};
        if (store_attachment(name,key,capacity,download_to,&d)) return 0;
        *remaining-=d.written;
        return 1;
    }
    return 0;
}

json_object *qq_upload_file(const char *url,const char *auth,const char *app,const char *name,int fd) {
    struct stat st;
    if (fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_nlink!=1 ||
        st.st_size<=0 || st.st_size>10*1024*1024) return NULL;
    /* Bound peak memory on the device when multiple bots deliver files. */
    static pthread_mutex_t upload_lock=PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&upload_lock);
    json_object *response=NULL;
    size_t size=(size_t)st.st_size, pos=0;
    char *encoded=malloc(4*((size+2)/3)+1);
    unsigned char chunk[24576];
    while (encoded && pos<size) {
        size_t need=size-pos<sizeof(chunk) ? size-pos : sizeof(chunk), got=0;
        while (got<need) {
            ssize_t n=pread(fd,chunk+got,need-got,pos+got);
            if (n<0 && errno==EINTR) continue;
            if (n<=0) break;
            got+=n;
        }
        if (got!=need) break;
        encode64((unsigned char *)encoded+4*(pos/3),chunk,(int)got);
        pos+=got;
    }
    if (encoded && pos==size) {
        json_object *body=json_object_new_object();
        json_object_object_add(body,"file_data",json_object_new_string(encoded));
        free(encoded); encoded=NULL;
        json_object_object_add(body,"file_name",json_object_new_string(name));
        json_object_object_add(body,"file_type",json_object_new_int(codex_image_type(name,fd)?1:4));
        json_object_object_add(body,"srv_send_msg",json_object_new_boolean(0));
        long status=qq_http("POST",url,auth,app,body,&response);
        json_object_put(body);
        if (status<200 || status>=300 || !*json_text(response,"file_info")) {
            json_object_put(response); response=NULL;
        }
    }
    free(encoded);
    pthread_mutex_unlock(&upload_lock);
    return response;
}
