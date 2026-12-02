#define _GNU_SOURCE
#include "site.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define GADGET "/sys/kernel/config/usb_gadget/g1/"
#define LINKS GADGET "configs/c1.1/"
#define USB_LEASES "/var/lib/misc/dnsmasq.leases"
#define DRIVER_TIMEOUT 300
#define CONTROL_ROOT "/run/codexlink-control/"
#define CONTROL_CLI "/usr/local/bin/codexlink-computer"

enum usb_mode { USB_OFF, USB_NCM, USB_ECM, USB_RNDIS, USB_DRIVE };
static const char *const modes[] = {"off", "ncm", "ecm", "rndis", "drivers"};
static const char *const functions[] = {
    NULL, "ncm.codexlink", "ecm.codexlink", "rndis.codexlink", "mass_storage.codexlink"
};
/* Windows caches composite interfaces by PID. NCM, RNDIS and storage use distinct PIDs. */
static const char *const usb_products[] = {"0xd001", "0x4ee4", "0xd004", "0x4d04", "0x4ee2"};
static const struct { const char *id, *name, *compat_image; enum usb_mode target; } systems[] = {
    {"windows7", "Windows 7", "rndis", USB_RNDIS},
    {"windows10", "Windows 10", "rndis", USB_NCM},
    {"windows11", "Windows 11", "rndis", USB_NCM},
    {"linux", "Linux", "linux-rndis", USB_NCM},
    {"macos", "macOS", NULL, USB_ECM}
};
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t tv_scan_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static pthread_t worker;
static int started, stopping;
static enum usb_mode current, preferred = USB_NCM;
static enum usb_mode driver_previous, driver_target;
static char driver_token[33];
static struct timespec driver_deadline;
static char computer_token[33];

static int control_call(const char *action, const char *value) {
    const char *const args[] = {CONTROL_CLI,action,value,NULL};
    return run(args,NULL,NULL,0,10);
}

static int read_line(const char *path, char *line, size_t size) {
    FILE *file = fopen(path, "r");
    if (!file) return -1;
    line[0] = 0;
    int ret = fgets(line, size, file) || feof(file) ? 0 : -1;
    fclose(file);
    line[strcspn(line, "\r\n")] = 0;
    return ret;
}

/* Reservations are process-local. Only acknowledged hints survive restart. */
struct pending_hint {
    struct pending_hint *next;
    const void *owner;
    char *id;
    char thread[101];
};
static struct pending_hint *hints;
static pthread_mutex_t hint_lock=PTHREAD_MUTEX_INITIALIZER;

void computer_context_result(const void *owner, const char *id, int accepted) {
    pthread_mutex_lock(&hint_lock);
    struct pending_hint **slot=&hints;
    while (*slot) {
        struct pending_hint *h=*slot;
        if (h->owner!=owner || (id && strcmp(id,h->id))) { slot=&h->next; continue; }
        char pending[160], confirmed[160];
        snprintf(pending,sizeof(pending),CONTROL_ROOT "pending-%s",h->thread);
        snprintf(confirmed,sizeof(confirmed),CONTROL_ROOT "hint-%s",h->thread);
        if (accepted) rename(pending,confirmed);
        unlink(pending);
        *slot=h->next;
        free(h->id);
        free(h);
        if (id) break;
    }
    pthread_mutex_unlock(&hint_lock);
}

int computer_input_context(json_object *input,const char *thread,const void *owner,const char *id) {
    char state[32], path[160], hint[1400];
    struct stat current, saved;
    if (read_line(CONTROL_ROOT "state",state,sizeof(state)) || strcmp(state,"connected")) return 0;
    if (!thread || !*thread || strlen(thread)>100 ||
        thread[strspn(thread,"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_")]) return 0;
    int result=-1;
    pthread_mutex_lock(&hint_lock);
    snprintf(path,sizeof(path),CONTROL_ROOT "hint-%s",thread);
    if (stat(CONTROL_ROOT "identity.pub",&current)) goto done;
    if (!stat(path,&saved) && saved.st_dev==current.st_dev && saved.st_ino==current.st_ino) {
        result=0;
        goto done;
    }
    for (struct pending_hint *h=hints; h; h=h->next)
        if (!strcmp(h->thread,thread) || (h->owner==owner && !strcmp(h->id,id))) goto done;
    struct pending_hint *h=calloc(1,sizeof(*h));
    if (!h) goto done;
    h->id=strdup(id);
    snprintf(path,sizeof(path),CONTROL_ROOT "pending-%s",thread);
    unlink(path);
    if (!h->id || link(CONTROL_ROOT "identity.pub",path) || stat(path,&current)) {
        free(h->id); free(h); goto done;
    }
    strcpy(h->thread,thread);
    h->owner=owner;
    h->next=hints;
    hints=h;
    static const struct {
        const char *id, *name, *commands;
    } profiles[] = {
        {"windows7", "Windows 7", "使用 Win32 桌面。screen FILE.jpg、click X Y、key KEY、text TEXT。"},
        {"windows10", "Windows 10", "使用 Windows 10 桌面截图和输入（screen FILE.jpg、click X Y、key KEY、text TEXT）。当前用户的 Windows 命令用 ssh [command...]。"},
        {"windows11", "Windows 11", "使用 Windows 11 桌面截图和输入（screen FILE.jpg、click X Y、key KEY、text TEXT）。优先通过 ssh [command...] 查询系统和执行当前用户的命令。"},
        {"linux", "Linux", "使用 ssh [command...] 执行受控端当前用户的 Linux shell 命令。"},
        {"macos", "macOS", "使用 ssh [command...] 执行受控端当前用户的 macOS shell 命令，采用 macOS 自带工具的语法。"},
        {"android", "Android 手机（USB 无障碍）", "先用 screen FILE.jpg 截图，按原始像素使用 click X Y、swipe X1 Y1 X2 Y2 [MS]。key BACK/HOME/RECENTS/ENTER 和 text 可操作当前界面。用户要开启 ADB 时，可引导到关于手机、版本号、开发者选项并由用户确认授权。此模式没有 ADB shell。"},
        {"android-usb", "Android 手机（有线 ADB）", "使用 adb shell 和 adb 子命令。界面操作使用 screen FILE.png、click X Y、swipe X1 Y1 X2 Y2 [MS]、key KEY、text TEXT。按截图原始像素和当前屏幕方向操作。"},
        {"android-wifi", "Android 手机（无线 ADB）", "通过当前配对的无线调试连接使用 adb shell 和 adb 子命令。界面操作使用 screen FILE.png、click X Y、swipe X1 Y1 X2 Y2 [MS]、key KEY、text TEXT。连接端口变化后由用户重新连接。"},
        {"android-tv-usb", "Android TV（有线 ADB）", "优先使用遥控器式导航 key UP/DOWN/LEFT/RIGHT/OK/BACK/HOME，并用 screen FILE.png 确认焦点。用 adb shell 查询或执行电视系统命令。电视界面可能只响应方向键。"},
        {"android-tv-wifi", "Android TV（无线 ADB）", "使用当前授权的电视网络调试连接。优先使用遥控器式导航 key UP/DOWN/LEFT/RIGHT/OK/BACK/HOME，并用 screen FILE.png 确认焦点。电视系统命令使用 adb shell。断开后请用户在页面重新连接，并在电视上确认调试授权。"},
    };
    char platform[32] = "";
    read_line(CONTROL_ROOT "platform",platform,sizeof(platform));
    const char *name="系统待确认", *commands="先确认设备系统和模式。";
    for (size_t i=0;i<sizeof(profiles)/sizeof(profiles[0]);i++) {
        if (strcmp(platform,profiles[i].id)) continue;
        name=profiles[i].name;
        commands=profiles[i].commands;
        break;
    }
    snprintf(hint,sizeof(hint),"<codexlink_computer_context>当前受控设备为%s。仅在用户要求操作该设备时使用，遵守当前授权。先用 codexlink-computer status 确认仍已连接。以下子命令均以 codexlink-computer 开头。%s</codexlink_computer_context>",name,commands);
    json_object *part=json_object_new_object();
    json_object_object_add(part,"type",json_object_new_string("text"));
    json_object_object_add(part,"text",json_object_new_string(hint));
    json_object_object_add(part,"text_elements",json_object_new_array());
    json_object_array_add(input,part);
    result=1;
done:
    pthread_mutex_unlock(&hint_lock);
    return result;
}

static int attribute(const char *path, const char *value) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t count = strlen(value);
    ssize_t written = write(fd, value, count);
    int closed = close(fd);
    return written == (ssize_t)count && !closed ? 0 : -1;
}

static int function_attr(enum usb_mode mode, const char *leaf, const char *value) {
    char path[256];
    snprintf(path, sizeof(path), GADGET "functions/%s/%s", functions[mode], leaf);
    return attribute(path, value);
}

static void link_path(enum usb_mode mode, char out[256]) {
    snprintf(out, 256, LINKS "%s", functions[mode]);
}

static enum usb_mode attached(void) {
    char path[256];
    for (enum usb_mode mode = USB_NCM; mode <= USB_DRIVE; mode++) {
        link_path(mode, path);
        struct stat info;
        if (!lstat(path, &info) && S_ISLNK(info.st_mode)) return mode;
    }
    return USB_OFF;
}

static int configure_network(void) {
    int fd = socket(AF_INET,SOCK_DGRAM | SOCK_CLOEXEC,0);
    if (fd < 0) return -1;
    struct ifreq req = {0};
    struct sockaddr_in address = {.sin_family = AF_INET};
    strcpy(req.ifr_name, USB_LAN_IFACE);
    inet_pton(AF_INET, USB_LAN_ADDRESS, &address.sin_addr);
    memcpy(&req.ifr_addr,&address,sizeof(address));
    int result = ioctl(fd,SIOCSIFADDR,&req);
    inet_pton(AF_INET,"255.255.255.0",&address.sin_addr);
    memcpy(&req.ifr_netmask,&address,sizeof(address));
    if (!result) result = ioctl(fd,SIOCSIFNETMASK,&req);
    if (!result) result = ioctl(fd,SIOCGIFFLAGS,&req);
    if (!result) {
        req.ifr_flags |= IFF_UP;
        result = ioctl(fd,SIOCSIFFLAGS,&req);
    }
    close(fd);
    return result ? -1 : 0;
}

static int prepare_function(enum usb_mode mode, const char *image) {
    char path[256];
    snprintf(path,sizeof(path),GADGET "functions/%s",functions[mode]);
    if (mkdir(path,0700) && errno != EEXIST) return -1;
    if (mode == USB_DRIVE) {
        return function_attr(mode,"lun.0/removable","1\n") ||
            function_attr(mode,"lun.0/ro","1\n") || function_attr(mode,"lun.0/file",image) ? -1 : 0;
    }
    char id[16], mac[32];
    if (read_line("/etc/codexlink-id",id,sizeof(id)) || strlen(id) != 8 ||
        strspn(id,"0123456789abcdefABCDEF") != 8) return -1;
    snprintf(mac,sizeof(mac),"02:55:%.2s:%.2s:%.2s:%.2s\n",id,id+2,id+4,id+6);
    if (function_attr(mode,"dev_addr",mac)) return -1;
    mac[4] = '6';
    return function_attr(mode,"host_addr",mac) || function_attr(mode,"ifname","cxusb%d\n") ? -1 : 0;
}

static int release_function(enum usb_mode mode) {
    char path[256];
    if (mode == USB_DRIVE) (void)function_attr(mode,"lun.0/file","\n");
    snprintf(path,sizeof(path),GADGET "functions/%s",functions[mode]);
    return rmdir(path) && errno != ENOENT ? -1 : 0;
}

static int gadget_identity(enum usb_mode mode, int verify) {
    int ms_descriptor = mode == USB_NCM || mode == USB_RNDIS;
    const struct { const char *name, *value; } attributes[] = {
        {"idProduct", mode == USB_OFF && !access(CONTROL_ROOT "ffs/ep2",F_OK) ? usb_products[USB_DRIVE] : usb_products[mode]},
        {"bDeviceClass", (mode || !access(CONTROL_ROOT "ffs/ep2",F_OK)) ? "0xef" : "0x00"},
        {"bDeviceSubClass", (mode || !access(CONTROL_ROOT "ffs/ep2",F_OK)) ? "0x02" : "0x00"},
        {"bDeviceProtocol", (mode || !access(CONTROL_ROOT "ffs/ep2",F_OK)) ? "0x01" : "0x00"},
        {"os_desc/use", ms_descriptor ? "1" : "0"},
    };
    char path[256], value[32];
    for (size_t i = 0; i < sizeof(attributes)/sizeof(attributes[0]); i++) {
        snprintf(path,sizeof(path),GADGET "%s",attributes[i].name);
        if (verify) {
            if (read_line(path,value,sizeof(value)) || strcmp(value,attributes[i].value)) return -1;
        } else if (attribute(path,attributes[i].value)) return -1;
    }
    if (!ms_descriptor) return 0;
    const char *leaf = mode == USB_NCM ? "os_desc/interface.ncm/compatible_id" :
        "os_desc/interface.rndis/compatible_id";
    const char *id = mode == USB_NCM ? "WINNCM" : "RNDIS";
    if (verify) {
        snprintf(path,sizeof(path),GADGET "functions/%s/%s",functions[mode],leaf);
        if (access(GADGET "os_desc/c1.1",F_OK) || read_line(path,value,sizeof(value)) ||
            strcmp(value,id)) return -1;
        if (mode == USB_NCM) return 0;
        return read_line(GADGET "functions/rndis.codexlink/os_desc/interface.rndis/sub_compatible_id",
            value,sizeof(value)) || strcmp(value,"5162001") ? -1 : 0;
    }
    if (access(GADGET "os_desc/c1.1",F_OK) && symlink(GADGET "configs/c1.1",GADGET "os_desc/c1.1")) return -1;
    if (attribute(GADGET "os_desc/qw_sign","MSFT100") || attribute(GADGET "os_desc/b_vendor_code","0xbc") ||
        function_attr(mode,leaf,id)) return -1;
    return mode == USB_RNDIS ? function_attr(mode,"os_desc/interface.rndis/sub_compatible_id","5162001") : 0;
}

static int ensure_adb_link(void) {
    return access(LINKS "adb",F_OK) ? symlink(GADGET "functions/ffs.adb",LINKS "adb") : 0;
}

static int configure(enum usb_mode mode, const char *image) {
    enum usb_mode previous = attached();
    char udc[64], path[256], target[192];
    if (access(GADGET "functions/ffs.adb",F_OK) || read_line(GADGET "UDC",udc,sizeof(udc))) return -1;
    int was_bound = *udc != 0;
    int raw_ready = !access(CONTROL_ROOT "ffs/ep2",F_OK);
    int need_raw = raw_ready;
    int need_media = raw_ready && mode != USB_DRIVE;
    int raw_matches = (!!access(LINKS "ffs.clraw",F_OK) == !need_raw) &&
        (!!access(LINKS "mass_storage.clmedia",F_OK) == !need_media);
    if (raw_matches && previous == mode && mode != USB_DRIVE && was_bound && !access(LINKS "adb",F_OK) && !gadget_identity(mode,1))
        return mode == USB_OFF ? 0 : configure_network();
    if (!was_bound) {
        if (access("/sys/class/udc/ci_hdrc.0",F_OK)) return -1;
        strcpy(udc,"ci_hdrc.0");
    }
    if (mode && (mode != previous || mode == USB_DRIVE) && prepare_function(mode,image)) return -1;
    if (was_bound && attribute(GADGET "UDC","\n")) return -1;
    if (unlink(LINKS "mass_storage.clmedia") && errno != ENOENT) return -1;
    if (unlink(LINKS "ffs.clraw") && errno != ENOENT) return -1;
    /* Preserve the established network/storage and ADB interface ordering. */
    int changed = unlink(LINKS "adb") && errno != ENOENT;
    if (!changed && previous) {
        link_path(previous,path);
        if (unlink(path) || (previous != mode && release_function(previous))) changed = -1;
    }
    if (!changed) changed = gadget_identity(mode,0);
    if (!changed && mode) {
        link_path(mode,path);
        snprintf(target,sizeof(target),GADGET "functions/%s",functions[mode]);
        changed = symlink(target,path);
    }
    /* Windows binds the existing storage composite PID with disk at MI_00 and ADB at MI_01. */
    if (!changed && need_media && mode == USB_OFF)
        changed = symlink(GADGET "functions/mass_storage.clmedia",LINKS "mass_storage.clmedia");
    int saved_error = errno;
    if (ensure_adb_link() && !changed) return -1;
    if (changed) { errno = saved_error; return -1; }
    if (need_raw && symlink(GADGET "functions/ffs.clraw",LINKS "ffs.clraw")) return -1;
    if (need_media && mode != USB_OFF &&
        symlink(GADGET "functions/mass_storage.clmedia",LINKS "mass_storage.clmedia")) return -1;
    usleep(250000);
    if (attribute(GADGET "UDC",udc)) return -1;
    if (mode != USB_OFF && mode != USB_DRIVE) return configure_network();
    return 0;
}

static void ensure_bound(void) {
    char udc[64];
    if (!access(CONTROL_ROOT "android-host", F_OK)) return;
    if (!read_line(GADGET "UDC",udc,sizeof(udc)) && !*udc && !ensure_adb_link())
        (void)attribute(GADGET "UDC","ci_hdrc.0");
}

static int apply(enum usb_mode mode, const char *image) {
    if (fixture_mode) { current = mode; return 0; }
    enum usb_mode previous = attached();
    if (!configure(mode,image)) { current = mode; return 0; }
    int saved_error = errno;
    if (previous == USB_DRIVE || configure(previous,NULL)) (void)configure(USB_OFF,NULL);
    if (mode && attached() != mode) (void)release_function(mode);
    /* Rebind ADB even if the failed switch already removed the other function. */
    ensure_bound();
    current = attached();
    errno = saved_error;
    return -1;
}

static int driver_image(const char *image, char path[PATH_MAX]) {
    if (!image) return 0;
    char leaf[80];
    snprintf(leaf,sizeof(leaf),"usb-drivers/%s.img",image);
    if (!state_path(path,PATH_MAX,leaf)) return 0;
    struct stat info;
    return !lstat(path,&info) && S_ISREG(info.st_mode) && info.st_uid == 0 &&
        !(info.st_mode & 022) && info.st_size >= 512 && info.st_size % 512 == 0;
}

static const char *standard_image(size_t system) {
    if (systems[system].target == USB_RNDIS) return systems[system].compat_image;
    if (systems[system].target == USB_NCM && systems[system].id[0] == 'w') return "windows";
    return systems[system].id;
}

static int persist_mode(enum usb_mode mode) {
    char path[PATH_MAX];
    if (!state_path(path,sizeof(path),"usb-lan-mode")) return -1;
    const char *saved = modes[mode];
    if (mode == USB_OFF && preferred == USB_ECM) saved = "off-ecm";
    if (mode == USB_OFF && preferred == USB_RNDIS) saved = "off-rndis";
    return write_atomic(path,saved,strlen(saved));
}

static void renew_driver(void) {
    clock_gettime(CLOCK_MONOTONIC,&driver_deadline);
    driver_deadline.tv_sec += DRIVER_TIMEOUT;
}

static int restore_driver(int complete) {
    enum usb_mode wanted = complete ? driver_target : driver_previous;
    if (apply(wanted,NULL)) {
        renew_driver();
        return -1;
    }
    if (complete && persist_mode(wanted)) {
        (void)apply(driver_previous,NULL);
        renew_driver();
        return -1;
    }
    if (complete) preferred = wanted;
    driver_token[0] = 0;
    return 0;
}

static void *restore_worker(void *unused) {
    (void)unused;
    pthread_mutex_lock(&lock);
    char path[PATH_MAX], contents[16];
    current = attached();
    enum usb_mode wanted = USB_OFF;
    if (state_path(path,sizeof(path),"usb-lan-mode") && !read_line(path,contents,sizeof(contents))) {
        if (!strcmp(contents,"ncm")) wanted = USB_NCM;
        else if (!strcmp(contents,"ecm")) wanted = USB_ECM;
        else if (!strcmp(contents,"rndis")) wanted = USB_RNDIS;
        else if (!strcmp(contents,"off-ecm")) preferred = USB_ECM;
        else if (!strcmp(contents,"off-rndis")) preferred = USB_RNDIS;
    }
    if (wanted) preferred = wanted;
    if (access(CONTROL_ROOT "android-host",F_OK) && apply(wanted,NULL))
        fprintf(stderr,"Could not restore CodexLink USB mode\n");
    ensure_bound();
    while (!stopping) {
        struct timespec until, now;
        clock_gettime(CLOCK_REALTIME,&until);
        until.tv_sec += 3;
        pthread_cond_timedwait(&wake,&lock,&until);
        clock_gettime(CLOCK_MONOTONIC,&now);
        if (!stopping) ensure_bound();
        if (!stopping && driver_token[0] && now.tv_sec >= driver_deadline.tv_sec &&
            restore_driver(0))
            fprintf(stderr,"Could not restore CodexLink USB network after driver disk timeout\n");
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

void usb_start(void) {
    if (!fixture_mode && pthread_create(&worker,NULL,restore_worker,NULL) == 0) started = 1;
}

void usb_stop(void) {
    if (!started) return;
    pthread_mutex_lock(&lock);
    stopping = 1;
    pthread_cond_signal(&wake);
    if (driver_token[0]) (void)restore_driver(0);
    pthread_mutex_unlock(&lock);
    pthread_join(worker,NULL);
}

static int bridge_enabled(void) {
    return access("/etc/systemd/system/multi-user.target.wants/codexlink-bridge.service",F_OK)==0;
}

static void add_client(json_object *clients,const char *ip,const char *mac,const char *name) {
    for (size_t i = 0; i < json_object_array_length(clients); i++)
        if (!strcmp(ip,json_text(json_object_array_get_idx(clients,i),"ip"))) return;
    struct in_addr address;
    if (inet_pton(AF_INET,ip,&address) != 1 ||
        (!bridge_enabled() && (ntohl(address.s_addr) & 0xffffff00u) != USB_LAN_SUBNET) ||
        strlen(mac) != 17 || strspn(mac,"0123456789abcdefABCDEF:") != 17) return;
    json_object *device = json_object_new_object();
    json_object_object_add(device,"ip",json_object_new_string(ip));
    json_object_object_add(device,"mac",json_object_new_string(mac));
    json_object_object_add(device,"name",json_object_new_string(name));
    json_object_array_add(clients,device);
}

static int usb_link_up(void) {
    char value[8];
    return !read_line("/sys/class/net/" USB_LAN_IFACE "/carrier",value,sizeof(value)) && !strcmp(value,"1");
}

static json_object *usb_clients(int link_up) {
    json_object *clients = json_object_new_array();
    char line[512], ip[16], mac[32], name[128], ifname[IFNAMSIZ];
    if (!link_up) return clients;
    FILE *file = bridge_enabled() ? NULL : fopen(USB_LEASES,"r");
    if (file) {
        long long expires;
        while (fgets(line,sizeof(line),file))
            if (sscanf(line,"%lld %31s %15s %127s",&expires,mac,ip,name) == 4 &&
                (!expires || expires > (long long)time(NULL)))
                add_client(clients,ip,mac,!strcmp(name,"*") ? "" : name);
        fclose(file);
    }
    file = fopen("/proc/net/arp","r");
    if (file) {
        unsigned flags;
        while (fgets(line,sizeof(line),file))
            if (sscanf(line,"%15s %*s %x %31s %*s %15s",ip,&flags,mac,ifname) == 4 &&
                (flags & 2) && !strcmp(ifname,USB_LAN_IFACE)) add_client(clients,ip,mac,"");
        fclose(file);
    }
    return clients;
}

static void tv_scan_batch(const char *interface, uint32_t own, uint32_t first, uint32_t last,
        json_object *addresses) {
    struct pollfd waiting[32];
    struct in_addr targets[32];
    nfds_t count = 0;
    for (uint32_t ip = first; ip < last; ip++) {
        if (ip == own) continue;
        int fd = socket(AF_INET,SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC,0);
        if (fd < 0) continue;
        struct sockaddr_in target = {.sin_family=AF_INET,.sin_port=htons(5555),.sin_addr={htonl(ip)}};
        if (setsockopt(fd,SOL_SOCKET,SO_BINDTODEVICE,interface,strlen(interface)+1) < 0 ||
            (connect(fd,(const struct sockaddr *)&target,sizeof(target)) < 0 && errno != EINPROGRESS)) {
            close(fd);
            continue;
        }
        targets[count] = target.sin_addr;
        waiting[count++] = (struct pollfd){.fd=fd,.events=POLLOUT};
    }
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC,&start);
    int budget = 300;
    for (nfds_t pending = count; pending && budget > 0; ) {
        if (poll(waiting,count,budget) <= 0) break;
        for (nfds_t i = 0; i < count; i++) {
            if (waiting[i].fd < 0 || !waiting[i].revents) continue;
            int error;
            socklen_t size = sizeof(error);
            char address[INET_ADDRSTRLEN];
            if (getsockopt(waiting[i].fd,SOL_SOCKET,SO_ERROR,&error,&size) == 0 && !error &&
                inet_ntop(AF_INET,&targets[i],address,sizeof(address)))
                json_object_array_add(addresses,json_object_new_string(address));
            close(waiting[i].fd);
            waiting[i].fd = -1;
            pending--;
        }
        clock_gettime(CLOCK_MONOTONIC,&now);
        budget = 300 - (int)((now.tv_sec-start.tv_sec)*1000 + (now.tv_nsec-start.tv_nsec)/1000000);
    }
    for (nfds_t i = 0; i < count; i++)
        if (waiting[i].fd >= 0) close(waiting[i].fd);
}

static int tv_adb_scan(struct mg_connection *conn) {
    if (pthread_mutex_trylock(&tv_scan_lock))
        return failure(conn,409,"正在搜索局域网设备，请稍候");
    struct ifaddrs *interfaces;
    if (getifaddrs(&interfaces) < 0) {
        pthread_mutex_unlock(&tv_scan_lock);
        return failure(conn,503,"无法读取局域网地址");
    }
    json_object *result = json_object_new_object(), *addresses = json_object_new_array();
    uint32_t seen[2];
    size_t count = 0;
    for (struct ifaddrs *entry = interfaces; entry && count < sizeof(seen)/sizeof(seen[0]); entry = entry->ifa_next) {
        if (!entry->ifa_addr || !entry->ifa_netmask || entry->ifa_addr->sa_family != AF_INET ||
            (entry->ifa_flags & (IFF_UP | IFF_RUNNING | IFF_BROADCAST)) != (IFF_UP | IFF_RUNNING | IFF_BROADCAST))
            continue;
        uint32_t own = ntohl(((struct sockaddr_in *)entry->ifa_addr)->sin_addr.s_addr);
        if ((own >> 24) != 10 && (own >> 20) != 0xac1 &&
            (own >> 16) != 0xc0a8 && (own >> 16) != 0xa9fe) continue;
        uint32_t mask = ntohl(((struct sockaddr_in *)entry->ifa_netmask)->sin_addr.s_addr);
        if (mask < 0xffffff00u) mask = 0xffffff00u;
        uint32_t network = own & mask, broadcast = network | ~mask;
        if (broadcast - network < 3 || (count && seen[0] == network)) continue;
        seen[count++] = network;
        for (uint32_t start = network+1; start < broadcast; start += 32)
            tv_scan_batch(entry->ifa_name,own,start,start+32 < broadcast ? start+32 : broadcast,addresses);
    }
    freeifaddrs(interfaces);
    pthread_mutex_unlock(&tv_scan_lock);
    json_object_object_add(result,"addresses",addresses);
    return response_json(conn,200,result);
}

static int computer_action(json_object *form, int interface, const char *action,
        const char **problem, char detail[320]) {
    const char *token = json_text(form,"Token");
    if (!strcmp(action,"computer-disconnect")) {
        if (control_call("cancel",NULL)) return 503;
        computer_token[0]=0;
        return 204;
    }
    if (!strcmp(action,"computer-start")) {
        const char *system = json_text(form,"System");
        int android = !strncmp(system,"android",7);
        int wired = !strcmp(system,"android-usb") || !strcmp(system,"android-tv-usb");
        if (interface == USB_LAN_ACCESS && (wired || !strcmp(system,"android"))) {
            *problem = "请用 Wi-Fi 打开管理页，再启动此 USB 控制模式";
            return 409;
        }
        if (driver_token[0]) { *problem="请先退出驱动安装窗口"; return 409; }
        unsigned char random[16];
        if (!random_data(random,sizeof(random))) return 500;
        const char *const args[] = {CONTROL_CLI,"start",system,NULL};
        if (run(args,NULL,detail,320,15)) {
            *problem = android && *detail ? detail : "无法启动控制。请检查是否已有配对窗口，或重新连接 USB。";
            return 409;
        }
        if (!strcmp(system,"android")) {
            char udc[64];
            if (read_line(GADGET "UDC",udc,sizeof(udc)) || !*udc ||
                attribute(GADGET "UDC","\n")) {
                (void)control_call("cancel",NULL);
                *problem="无法刷新 Android USB 安装盘";
                return 503;
            }
            usleep(350000);
            if (attribute(GADGET "UDC",udc)) {
                (void)control_call("cancel",NULL);
                ensure_bound();
                *problem="无法重新连接 Android USB 安装盘";
                return 503;
            }
        }
        for (size_t i=0;i<sizeof(random);i++) snprintf(computer_token+2*i,3,"%02x",random[i]);
        return 200;
    }
    if (!computer_token[0] || strlen(token)!=32 || !constant_equal(computer_token,token,32)) {
        *problem="连接窗口已过期，请重新开始"; return 409;
    }
    if (!strcmp(action,"computer-cancel")) {
        if (control_call("cancel",NULL)) return 503;
        computer_token[0]=0;
        return 204;
    }
    if (!strcmp(action,"computer-tv-scan")) {
        char platform[32], state[24];
        if (read_line(CONTROL_ROOT "platform",platform,sizeof(platform)) ||
            read_line(CONTROL_ROOT "state",state,sizeof(state)) ||
            strcmp(platform,"android-tv-wifi") || strcmp(state,"setup")) {
            *problem="请先开始电视的无线 ADB 连接";
            return 409;
        }
        return 200;
    }
    if (!strcmp(action,"computer-adb-confirm")) {
        const char *const args[] = {CONTROL_CLI,"adb-confirm",NULL};
        const char *input = json_object_to_json_string_ext(form,JSON_C_TO_STRING_PLAIN);
        if (strlen(input)>2047) { *problem="ADB 连接信息过长"; return 400; }
        if (run(args,input,detail,320,18)) {
            *problem=*detail ? detail : "ADB 连接失败。请检查手机或电视上的调试状态";
            return 409;
        }
        return 204;
    }
    if (!strcmp(action,"computer-confirm")) {
        const char *pin=json_text(form,"Pairing");
        if (strlen(pin)!=6 || strspn(pin,"0123456789")!=6) { *problem="请输入六位数字"; return 400; }
        if (control_call("confirm",pin)) { *problem="请确认电脑端已允许控制，并核对六位配对码"; return 409; }
        return 204;
    }
    return 400;
}

int usb_handle(struct mg_connection *conn, int interface) {
    const char *method = mg_get_request_info(conn)->request_method;
    if (!strcmp(method,"GET") || !strcmp(method,"HEAD")) {
        pthread_mutex_lock(&lock);
        json_object *result = json_object_new_object(), *list = json_object_new_array();
        int link_up = usb_link_up();
        char bridge_state[24]="waiting";
        read_line("/run/codexlink-bridge/status",bridge_state,sizeof(bridge_state));
        json_object_object_add(result,"connectionMode",json_object_new_string(bridge_enabled()?"bridge":"dhcp"));
        json_object_object_add(result,"bridgeState",json_object_new_string(bridge_state));
        json_object_object_add(result,"mode",json_object_new_string(modes[current]));
        json_object_object_add(result,"gateway",json_object_new_string(USB_LAN_ADDRESS));
        json_object_object_add(result,"viaUSB",json_object_new_boolean(interface == USB_LAN_ACCESS));
        json_object_object_add(result,"linkUp",json_object_new_boolean(link_up));
        json_object_object_add(result,"devices",usb_clients(link_up));
        {
            char state[24]="idle";
            if (read_line(CONTROL_ROOT "state",state,sizeof(state))) strcpy(state,"idle");
            json_object_object_add(result,"computer",json_object_new_string(state));
            char platform[32] = "";
            read_line(CONTROL_ROOT "platform",platform,sizeof(platform));
            json_object_object_add(result,"computerPlatform",json_object_new_string(platform));
            char message[320] = "";
            if (!read_line(CONTROL_ROOT "adb-feedback",message,sizeof(message)) && *message)
                json_object_object_add(result,"computerMessage",json_object_new_string(message));
        }
        for (size_t i = 0; i < sizeof(systems)/sizeof(systems[0]); i++) {
            char path[PATH_MAX];
            json_object *os = json_object_new_object();
            json_object_object_add(os,"id",json_object_new_string(systems[i].id));
            json_object_object_add(os,"name",json_object_new_string(systems[i].name));
            json_object_object_add(os,"available",json_object_new_boolean(driver_image(standard_image(i),path)));
            json_object_object_add(os,"compatAvailable",json_object_new_boolean(driver_image(systems[i].compat_image,path)));
            if (!strcmp(systems[i].id,"linux"))
                json_object_object_add(os,"alternateAvailable",json_object_new_boolean(driver_image("linux-ecm",path)));
            json_object_array_add(list,os);
        }
        json_object_object_add(result,"systems",list);
        pthread_mutex_unlock(&lock);
        return response_json(conn,200,result);
    }
    if (strcmp(method,"POST")) return failure(conn,405,"请求方式无效");
    json_object *form = request_json(conn);
    if (!form) return failure(conn,400,"请求格式无效");
    const char *mode = json_text(form,"Mode"), *problem = "无法切换 USB 模式";
    int tv_scan = !strcmp(mode,"computer-tv-scan");
    char token[sizeof(driver_token)] = "", detail[320] = "";
    int status = 204;
    pthread_mutex_lock(&lock);
    if (!strcmp(mode,"connection-mode")) {
        const char *selection=json_text(form,"ConnectionMode");
        int bridge=!strcmp(selection,"bridge");
        if (current!=USB_OFF || driver_token[0]) { status=409; problem="请先关闭 USB 网卡"; }
        else if (!bridge && strcmp(selection,"dhcp")) { status=400; problem="未知连接模式"; }
        else if (bridge!=bridge_enabled()) {
            const char *const args[]={"/usr/bin/systemctl",bridge?"enable":"disable","--now","codexlink-bridge.service",NULL};
            if (run(args,NULL,NULL,0,15)) {
                const char *const undo[]={"/usr/bin/systemctl",bridge?"disable":"enable","--now","codexlink-bridge.service",NULL};
                run(undo,NULL,NULL,0,15);
                status=500; problem="连接模式切换失败";
            }
        }
    } else if (!strncmp(mode,"computer-",9)) {
        status = computer_action(form,interface,mode,&problem,detail);
        if (status == 200) strcpy(token,computer_token);
    } else if (!access(CONTROL_ROOT "android-host",F_OK)) {
        status=409; problem="请先结束有线 ADB 控制";
    } else if (!strcmp(mode,"keepalive") || !strcmp(mode,"restore")) {
        const char *given = json_text(form,"Token");
        if (driver_token[0] && strlen(given) == 32 && constant_equal(given,driver_token,32)) {
            if (!strcmp(mode,"keepalive")) renew_driver();
            else {
                json_object *complete;
                int done = json_object_object_get_ex(form,"Complete",&complete) &&
                    json_object_is_type(complete,json_type_boolean) && json_object_get_boolean(complete);
                if (restore_driver(done)) status = 500;
            }
        } else if (driver_token[0] || !strcmp(mode,"keepalive")) {
            status = 409; problem = "驱动盘会话已结束或由另一个页面控制";
        }
    } else if (driver_token[0]) {
        status = 409; problem = "请先退出驱动安装窗口";
    } else if (!strcmp(mode,"drivers")) {
        const char *system = json_text(form,"System");
        const char *plan = json_text(form,"Plan");
        int compat = !strcmp(plan,"compat");
        int alternate = !strcmp(system,"linux") && !strcmp(plan,"ecm");
        size_t i;
        char path[PATH_MAX];
        for (i = 0; i < sizeof(systems)/sizeof(systems[0]); i++) if (!strcmp(system,systems[i].id)) break;
        const char *image = NULL;
        if (i < sizeof(systems)/sizeof(systems[0]))
            image = compat ? systems[i].compat_image : alternate ? "linux-ecm" : standard_image(i);
        if (interface == USB_LAN_ACCESS) {
            status = 409; problem = "请先通过 Wi-Fi 打开管理页，再切换到驱动盘";
        } else if (!driver_image(image,path)) {
            status = 404; problem = compat ? "此系统暂无兼容模式配置盘" : "此系统暂无可用的离线驱动包";
        } else {
            unsigned char random[16];
            if (!random_data(random,sizeof(random))) status = 500;
            else {
                driver_previous = current;
                if (apply(USB_DRIVE,path)) status = 500;
                else {
                    driver_target = compat ? USB_RNDIS : alternate ? USB_ECM : systems[i].target;
                    for (size_t n = 0; n < sizeof(random); n++) snprintf(token+2*n,3,"%02x",random[n]);
                    strcpy(driver_token,token);
                    renew_driver();
                    status = 200;
                }
            }
        }
    } else {
        enum usb_mode wanted = USB_OFF;
        if (!strcmp(mode,"ncm")) wanted = USB_NCM;
        else if (!strcmp(mode,"ecm")) wanted = USB_ECM;
        else if (!strcmp(mode,"rndis")) wanted = USB_RNDIS;
        else if (!strcmp(mode,"on")) wanted = preferred;
        else if (strcmp(mode,"off")) { status = 400; problem = "USB 模式无效"; }
        if (status == 204) {
            enum usb_mode previous = current;
            if (apply(wanted,NULL)) status = 500;
            else if (persist_mode(wanted)) {
                (void)apply(previous,NULL);
                status = 500;
            } else if (wanted) preferred = wanted;
        }
    }
    pthread_mutex_unlock(&lock);
    json_object_put(form);
    if (status == 200) {
        if (tv_scan) return tv_adb_scan(conn);
        json_object *result = json_object_new_object();
        json_object_object_add(result,"token",json_object_new_string(token));
        return response_json(conn,200,result);
    }
    return status == 204 ? reply(conn,204,"application/json","",NULL,0) : failure(conn,status,problem);
}
