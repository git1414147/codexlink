#define _GNU_SOURCE
#include "site.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <ifaddrs.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#define NM "/usr/bin/nmcli"
#define STA "openstick-client"
#define AP "openstick-setup"
#define STA_ID "5fd37c70-304a-4901-a02f-70ae678e6827"
#define AP_ID "d3b74a1d-35c7-40a8-a708-ee9b5f597566"
#define AP_ADDRESS "192.168.73.1"
#define TUNNEL "codexlink-tunnel.service"
#define WLAN "wlan0"

static char id[9], ssid[24], hostname[35], wifi_ip[INET_ADDRSTRLEN];
static pthread_mutex_t guard = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t update_guard = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t tunnel_guard = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t queue = PTHREAD_COND_INITIALIZER;
static pthread_t worker, button_worker;
static int worker_started, button_started, stopping;
static pid_t mdns[3];
static char published[INET_ADDRSTRLEN];
static const char *mode = "starting", *message = "正在检测 Wi-Fi";
static json_object *settings, *networks, *peers, *probe_results;
static const char *scan_status = "";
static char connected_ssid[33];
static int owner;
static unsigned requests;
enum flag { CONNECT = 1, SCAN = 2, HOTSPOT = 4, CLEAR = 8 };

static void state(const char *new_mode, const char *text) {
    pthread_mutex_lock(&guard);
    mode = new_mode;
    message = text;
    pthread_mutex_unlock(&guard);
}

static void notify(unsigned action) {
    if (fixture_mode) return;
    pthread_mutex_lock(&guard);
    if (action & SCAN) scan_status = "scanning";
    requests |= action;
    pthread_cond_signal(&queue);
    pthread_mutex_unlock(&guard);
}

static int exists(const char *leaf) {
    char path[PATH_MAX];
    return state_path(path, sizeof(path), leaf) && access(path, F_OK) == 0;
}

static json_object *default_settings(const char *hotspot) {
    json_object *obj = json_object_new_object();
    const char *keys[] = {"SSID", "WiFiPassword", "Address", "Gateway", "DNS", NULL};
    for (const char **key = keys; *key; key++) json_object_object_add(obj, *key, json_object_new_string(""));
    json_object_object_add(obj, "HotspotPassword", json_object_new_string(hotspot));
    json_object_object_add(obj, "Hidden", json_object_new_boolean(false));
    return obj;
}

static json_object *saved_wifi(json_object *config) {
    json_object *saved = NULL;
    json_object_object_get_ex(config, "SavedWiFi", &saved);
    return saved;
}

static json_object *wifi_profile(json_object *config) {
    json_object *profile = default_settings("");
    const char *fields[] = {"SSID", "WiFiPassword", "Address", "Gateway", "DNS", "Hidden", NULL};
    for (const char **field = fields; *field; field++) {
        json_object *value;
        if (json_object_object_get_ex(config, *field, &value))
            json_object_object_add(profile, *field, json_object_get(value));
    }
    return profile;
}

static json_object *with_wifi(json_object *current, json_object *saved) {
    json_object *first = json_object_array_get_idx(saved, 0);
    json_object *next = first ? wifi_profile(first) : default_settings(json_text(current, "HotspotPassword"));
    json_object_object_add(next, "HotspotPassword", json_object_new_string(json_text(current, "HotspotPassword")));
    json_object_object_add(next, "SavedWiFi", saved);
    return next;
}

static int save(json_object *proposed) {
    char path[PATH_MAX];
    if (!state_path(path, sizeof(path), "settings.json")) return -1;
    const char *body = json_object_to_json_string_ext(proposed, JSON_C_TO_STRING_PLAIN);
    if (write_atomic(path, body, strlen(body)) < 0) return -1;
    pthread_mutex_lock(&guard);
    json_object_put(settings);
    settings = json_object_get(proposed);
    pthread_mutex_unlock(&guard);
    return 0;
}

static json_object *settings_read(void) {
    pthread_mutex_lock(&guard);
    json_object *current = json_object_get(settings);
    pthread_mutex_unlock(&guard);
    return current;
}

static int valid_password(const char *password, int hex_allowed) {
    size_t length = strlen(password);
    if ((length >= 8 && length <= 63) && !strpbrk(password, "\n\r")) return 1;
    return hex_allowed && length == 64 && strspn(password, "0123456789abcdefABCDEF") == 64;
}

static int validate_address(const char *address, const char *gateway) {
    if (!*address) return !*gateway;
    const char *slash = strchr(address, '/');
    if (!slash || strchr(slash + 1, '/')) return 0;
    int prefix;
    char extra;
    if (sscanf(slash + 1, "%d%c", &prefix, &extra) != 1 || prefix < 0 || prefix > 32) return 0;
    char ip[INET_ADDRSTRLEN];
    size_t length = (size_t)(slash - address);
    if (length >= sizeof(ip)) return 0;
    memcpy(ip, address, length);
    ip[length] = 0;
    struct in_addr left, right;
    if (!inet_pton(AF_INET, ip, &left) || !inet_pton(AF_INET, gateway, &right) || left.s_addr == right.s_addr)
        return 0;
    uint32_t mask = prefix ? UINT32_MAX << (32 - prefix) : 0;
    return (ntohl(left.s_addr) & mask) == (ntohl(right.s_addr) & mask);
}

static int validate_dns(const char *dns) {
    if (!*dns) return 1;
    int count = 0;
    for (const char *part = dns; *part;) {
        char addr[INET_ADDRSTRLEN];
        size_t len = strcspn(part, ",");
        if (!len || len >= sizeof(addr) || ++count > 3 || (part[len] && !part[len+1])) return 0;
        memcpy(addr, part, len);
        addr[len] = 0;
        struct in_addr parsed;
        if (!inet_pton(AF_INET, addr, &parsed)) return 0;
        part += len;
        if (*part) part++;
    }
    return 1;
}

static void escaped_key(FILE *out, const char *value) {
    if (*value == ' ') {
        fputs("\\s", out);
        value++;
    }
    for (; *value; value++) {
        if (*value == '\\') fputc('\\', out);
        fputc(*value, out);
    }
}

static int profile(int hotspot, json_object *config) {
    size_t length = 0;
    char *file = NULL;
    FILE *out = open_memstream(&file, &length);
    if (!out) return -1;
    const char *name = hotspot ? AP : STA, *uuid = hotspot ? AP_ID : STA_ID;
    fprintf(out, "[connection]\nid=%s\nuuid=%s\ntype=wifi\ninterface-name=wlan0\nautoconnect=false\n\n[wifi]\n", name, uuid);
    if (hotspot) fprintf(out, "mode=ap\nband=bg\nssid=%s\n", ssid);
    else {
        fputs("mode=infrastructure\nssid=", out);
        for (const unsigned char *p = (const unsigned char *)json_text(config, "SSID"); *p; p++)
            fprintf(out, "%u;", *p);
        json_object *hidden = NULL;
        (void)json_object_object_get_ex(config, "Hidden", &hidden);
        fprintf(out, "\nhidden=%s\n", json_object_get_boolean(hidden) ? "true" : "false");
    }
    const char *password = json_text(config, hotspot ? "HotspotPassword" : "WiFiPassword");
    if (*password) {
        fputs("\n[wifi-security]\nkey-mgmt=wpa-psk\npsk=", out);
        escaped_key(out, password);
        fputc('\n', out);
        if (hotspot) fputs("proto=rsn;\npairwise=ccmp;\ngroup=ccmp;\n", out);
    }
    fputs("\n[ipv4]\n", out);
    const char *address = json_text(config, "Address");
    const char *dns = json_text(config, "DNS");
    if (hotspot) fprintf(out, "method=manual\naddress1=%s/24\nnever-default=true\n", AP_ADDRESS);
    else if (*address) fprintf(out, "method=manual\naddress1=%s,%s\n", address, json_text(config, "Gateway"));
    else fputs("method=auto\n", out);
    if (!hotspot && *dns) {
        fputs("ignore-auto-dns=true\ndns=", out);
        for (const char *p = dns; *p; p++) fputc(*p == ',' ? ';' : *p, out);
        fputs(";\n", out);
    }
    fprintf(out, "\n[ipv6]\nmethod=%s\n", hotspot ? "disabled" : "auto");
    fclose(out);
    char location[PATH_MAX];
    snprintf(location, sizeof(location), "/etc/NetworkManager/system-connections/%s.nmconnection", name);
    int result = write_atomic(location, file, length);
    free(file);
    if (result < 0) return result;
    const char *load[] = {NM, "connection", "load", location, NULL};
    return run(load, NULL, NULL, 0, 3);
}

static json_object *read_networks(int rescan) {
    const char *args[] = {NM, "--colors", "no", "-w", "8", "-t", "-f", "SSID,SIGNAL,SECURITY",
        "device", "wifi", "list", "ifname", WLAN, "--rescan", rescan ? "yes" : "no", NULL};
    char output[16384];
    if (run(args, NULL, output, sizeof(output), 9)) return NULL;
    json_object *array = json_object_new_array();
    char *save, *line = strtok_r(output, "\n", &save);
    while (line) {
        char *field[3] = {line, NULL, NULL};
        unsigned count = 0;
        char *dest = line;
        for (char *p = line; *p; p++) {
            if (*p == '\\' && p[1]) *dest++ = *++p;
            else if (*p == ':' && count < 2) {
                *dest++ = 0;
                field[++count] = dest;
            } else *dest++ = *p;
        }
        *dest = 0;
        if (count == 2 && *field[0] && strcmp(field[0], ssid)) {
            int duplicate = 0;
            for (size_t i = 0; i < json_object_array_length(array); i++)
                if (!strcmp(json_text(json_object_array_get_idx(array, i), "SSID"), field[0])) duplicate = 1;
            if (!duplicate) {
                json_object *item = json_object_new_object();
                json_object_object_add(item, "SSID", json_object_new_string(field[0]));
                json_object_object_add(item, "Signal", json_object_new_int(atoi(field[1])));
                json_object_object_add(item, "Security", json_object_new_string(field[2]));
                json_object_array_add(array, item);
            }
        }
        line = strtok_r(NULL, "\n", &save);
    }
    return array;
}

static void scan_cached(void) {
    json_object *array = read_networks(0);
    if (!array) return;
    pthread_mutex_lock(&guard);
    json_object_put(networks);
    networks = array;
    pthread_mutex_unlock(&guard);
}

static int has_network(json_object *list, const char *name) {
    for (size_t i = 0; i < json_object_array_length(list); i++)
        if (!strcmp(json_text(json_object_array_get_idx(list, i), "SSID"), name)) return 1;
    return 0;
}

static long long last_scan(const char *path) {
    const char *args[] = {"/usr/bin/busctl", "--system", "get-property", "org.freedesktop.NetworkManager",
        path, "org.freedesktop.NetworkManager.Device.Wireless", "LastScan", NULL};
    char output[64];
    long long stamp;
    return !run(args, NULL, output, sizeof(output), 2) && sscanf(output, "x %lld", &stamp) == 1 ? stamp : -2;
}

static int scan_batch(const char *path, json_object *saved, size_t first, size_t end) {
    // This radio accepts four scan SSIDs. Keep one slot for the nearby-network scan.
    const char *args[17] = {NM, "-w", "4", "device", "wifi", "rescan", "ifname", WLAN, "ssid", ""};
    size_t offset = 10;
    for (size_t i = first; i < end; i++) {
        args[offset++] = "ssid";
        args[offset++] = json_text(json_object_array_get_idx(saved, i), "SSID");
    }
    args[offset] = NULL;
    long long before = last_scan(path);
    if (before < -1 || run(args, NULL, NULL, 0, 5)) return 0;
    for (int tries = 0; tries < 25; tries++) {
        pthread_mutex_lock(&guard);
        int stop = stopping;
        pthread_mutex_unlock(&guard);
        if (stop) return 0;
        usleep(400000);
        long long stamp = last_scan(path);
        if (stamp >= 0 && stamp != before) return 1;
    }
    return 0;
}

static void scan_saved(void) {
    json_object *config = settings_read(), *saved = saved_wifi(config);
    json_object *results = json_object_new_object();
    const char *device[] = {NM, "-g", "GENERAL.DBUS-PATH", "device", "show", WLAN, NULL};
    char path[256];
    int have_path = !run(device, NULL, path, sizeof(path), 3) && path[0] == '/';
    size_t count = json_object_array_length(saved);
    json_object *list = NULL;
    int complete = 1;
    for (size_t first = 0; first < count; first += 3) {
        size_t end = count - first > 3 ? first + 3 : count;
        json_object *after = have_path && scan_batch(path, saved, first, end) ? read_networks(0) : NULL;
        if (!after) {
            pthread_mutex_lock(&guard);
            int stop = stopping;
            pthread_mutex_unlock(&guard);
            complete = 0;
            if (stop) break;
            continue;
        }
        for (size_t i = first; i < end; i++) {
            const char *name = json_text(json_object_array_get_idx(saved, i), "SSID");
            json_object_object_add(results, name, json_object_new_boolean(has_network(after, name)));
        }
        json_object_put(list);
        list = after;
    }
    if (!count) list = read_networks(1);
    json_object_put(config);
    pthread_mutex_lock(&guard);
    if (list) {
        json_object_put(networks);
        networks = list;
    }
    json_object_put(probe_results);
    probe_results = results;
    scan_status = requests & SCAN ? "scanning" : complete && list ? "done" : "partial";
    pthread_mutex_unlock(&guard);
}

static int inspect(char active[64]) {
    const char *args[] = {NM, "-g", "GENERAL.CONNECTION,IP4.ADDRESS", "device", "show", WLAN, NULL};
    char result[512] = "", *ip = NULL;
    if (!run(args, NULL, result, sizeof(result), 3)) ip = strchr(result, '\n');
    if (ip) {
        *ip++ = 0;
        ip[strcspn(ip, "/\r\n")] = 0;
    }
    snprintf(active, 64, "%.63s", result);
    struct in_addr ipaddr;
    int valid = ip && inet_pton(AF_INET, ip, &ipaddr);
    pthread_mutex_lock(&guard);
    snprintf(wifi_ip, sizeof(wifi_ip), "%s", valid ? ip : "");
    pthread_mutex_unlock(&guard);
    return valid;
}

static void disconnect_wifi(void) {
    const char *args[] = {NM, "-w", "3", "device", "disconnect", WLAN, NULL};
    run(args, NULL, NULL, 0, 4);
}

static void set_connected(const char *name) {
    pthread_mutex_lock(&guard);
    snprintf(connected_ssid, sizeof(connected_ssid), "%s", name);
    pthread_mutex_unlock(&guard);
}

static void hotspot(void) {
    char active[64];
    set_connected("");
    json_object *config = settings_read();
    int made = profile(1, config);
    json_object_put(config);
    const char *up[] = {NM, "-w", "12", "connection", "up", "uuid", AP_ID, "ifname", WLAN, NULL};
    if (made == 0 && run(up, NULL, NULL, 0, 13) == 0) {
        inspect(active);
        state("hotspot", "配置热点已开启");
    } else state("error", "热点启动失败，将自动重试");
}

static int hotspot_empty(void) {
    const char service[] = "fi.w1.wpa_supplicant1";
    const char *lookup[] = {"/usr/bin/busctl", "--system", "call", service,
        "/fi/w1/wpa_supplicant1", service, "GetInterface", "s", WLAN, NULL};
    char output[256], path[192];
    if (run(lookup, NULL, output, sizeof(output), 2) ||
        sscanf(output, "o \"%191[^\"]", path) != 1 || path[0] != '/') return 0;
    const char *stations[] = {"/usr/bin/busctl", "--system", "get-property", service,
        path, "fi.w1.wpa_supplicant1.Interface", "Stations", NULL};
    /* Association state includes clients that have not obtained a DHCP lease. */
    return !run(stations, NULL, output, sizeof(output), 2) && !strcmp(output, "ao 0");
}

static int retry_hotspot_now(void) {
    if (!hotspot_empty()) return 0;
    pthread_mutex_lock(&guard);
    int allowed = !stopping && !requests;
    pthread_mutex_unlock(&guard);
    return allowed;
}

static void connect_wifi(int retry_hotspot) {
    json_object *config = settings_read(), *saved = saved_wifi(config);
    size_t total = json_object_array_length(saved);
    if (retry_hotspot && (!total || !retry_hotspot_now())) {
        json_object_put(config);
        return;
    }
    set_connected("");
    if (total && !retry_hotspot) state("connecting", "正在尝试连接已保存的 Wi-Fi");
    for (size_t i = 0; i < total; i++) {
        json_object *profile_data = json_object_array_get_idx(saved, i);
        char active[64];
        const char *up[] = {NM, "-w", "15", "connection", "up", "uuid", STA_ID, "ifname", WLAN, NULL};
        if (profile(0, profile_data)) continue;
        if (retry_hotspot) {
            /* A device can join while the saved profile is being loaded. */
            if (!retry_hotspot_now()) break;
            retry_hotspot = 0;
            state("connecting", "正在尝试连接已保存的 Wi-Fi");
        }
        if (!run(up, NULL, NULL, 0, 16) && inspect(active) && !strcmp(active, STA)) {
            set_connected(json_text(profile_data, "SSID"));
            state("client", "已连接到 Wi-Fi");
            json_object_put(config);
            scan_cached();
            return;
        }
    }
    json_object_put(config);
    if (retry_hotspot) return;
    if (total) disconnect_wifi();
    hotspot();
}

static void clean_publication(void) {
    for (size_t i = 0; i < 3; i++) {
        if (mdns[i] > 0) {
            kill(mdns[i], SIGTERM);
            while (waitpid(mdns[i], NULL, 0) < 0 && errno == EINTR) {}
            mdns[i] = 0;
        }
    }
}

static pid_t publish(const char *const args[]) {
    pid_t child = fork();
    if (child == 0) {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); }
        execv(args[0], (char *const *)args);
        _exit(127);
    }
    return child;
}

static int http_status(const char *host, unsigned port, const char *path, char *body, size_t capacity) {
    if (capacity) *body = 0;
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    if (!inet_pton(AF_INET, host, &addr.sin_addr)) return 0;
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    int status = 0;
    char small[2049], *result = small;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        if (errno != EINPROGRESS) goto done;
        struct pollfd pending = {.fd = fd, .events = POLLOUT};
        if (poll(&pending, 1, 500) <= 0) goto done;
        int error = 0;
        socklen_t length = sizeof(error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) < 0 || error) goto done;
    }
    fcntl(fd, F_SETFL, 0);
    struct timeval timeout = {.tv_usec = 500000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    char query[160];
    int n = snprintf(query, sizeof(query), "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n", path, host);
    if (n <= 0 || (size_t)n >= sizeof(query) || send(fd, query, (size_t)n, MSG_NOSIGNAL) != n) goto done;
    size_t limit = sizeof(small);
    if (capacity > limit) {
        limit = capacity + 512;
        result = malloc(limit);
        if (!result) goto done;
    }
    size_t count = 0;
    while (count < limit-1) {
        ssize_t got = recv(fd, result+count, limit-1-count, 0);
        if (got <= 0) break;
        count += (size_t)got;
    }
    result[count] = 0;
    if (sscanf(result, "HTTP/%*s %d", &status) != 1) status = 0;
    char *content = strstr(result, "\r\n\r\n");
    if (content && capacity) snprintf(body, capacity, "%s", content+4);
done:
    if (result != small) free(result);
    close(fd);
    return status;
}

static int on_wlan_subnet(const char *address) {
    struct in_addr peer;
    if (!inet_pton(AF_INET, address, &peer)) return 0;
    struct ifaddrs *list;
    if (getifaddrs(&list) < 0) return 0;
    int ok = 0;
    for (struct ifaddrs *i = list; i; i = i->ifa_next) {
        if (strcmp(i->ifa_name, WLAN) || !i->ifa_addr || !i->ifa_netmask || i->ifa_addr->sa_family != AF_INET) continue;
        struct in_addr own = ((struct sockaddr_in *)i->ifa_addr)->sin_addr;
        struct in_addr mask = ((struct sockaddr_in *)i->ifa_netmask)->sin_addr;
        if (own.s_addr != peer.s_addr && (own.s_addr & mask.s_addr) == (peer.s_addr & mask.s_addr)) ok = 1;
    }
    freeifaddrs(list);
    return ok;
}

static json_object *discover(int *has_owner) {
    const char *command[] = {"/usr/bin/avahi-browse", "--resolve", "--terminate", "--parsable",
                             "--ignore-local", "_codexlink._tcp", NULL};
    char result[32768];
    json_object *nodes = json_object_new_array();
    if (run(command, NULL, result, sizeof(result), 2)) return nodes;
    char *context, *line = strtok_r(result, "\n", &context);
    for (; line; line = strtok_r(NULL, "\n", &context)) {
        char *values[10], *next = line;
        size_t count = 0;
        while (next && count < 10) values[count++] = strsep(&next, ";");
        if (count != 10 || strcmp(values[0], "=") || strcmp(values[1], WLAN) || strcmp(values[2], "IPv4") ||
            strcmp(values[4], "_codexlink._tcp") || strcmp(values[8], "80") || !on_wlan_subnet(values[7])) continue;
        const char *host = values[6], *identity = strstr(values[9], "id=");
        if (strlen(host) != 20 || strncmp(host, "codexlink-", 10) || strcmp(host+14, ".local") || !identity ||
            strlen(identity+3) < 8 || strspn(identity+3, "0123456789abcdef") != 8 ||
            strncmp(identity+7, host+10, 4) || !strncmp(identity+3, id, 8)) continue;
        char candidate[9];
        memcpy(candidate, identity+3, 8); candidate[8] = 0;
        int duplicate = 0;
        for (size_t i = 0; i < json_object_array_length(nodes); i++)
            if (!strcmp(json_text(json_object_array_get_idx(nodes, i), "Host"), host)) duplicate = 1;
        if (duplicate) continue;
        char health[512];
        if (http_status(values[7], 80, "/codexlink-health", health, sizeof(health)) != 200) continue;
        json_object *reported = json_tokener_parse(health), *reported_owner = NULL;
        if (strcmp(json_text(reported, "ID"), candidate)) { if (reported) json_object_put(reported); continue; }
        (void)json_object_object_get_ex(reported, "Owner", &reported_owner);
        if (json_object_get_boolean(reported_owner)) *has_owner = 1;
        json_object_put(reported);
        json_object *peer = json_object_new_object();
        json_object_object_add(peer, "ID", json_object_new_string(candidate));
        json_object_object_add(peer, "Host", json_object_new_string(host));
        json_object_object_add(peer, "IP", json_object_new_string(values[7]));
        json_object_array_add(nodes, peer);
    }
    return nodes;
}

static void advertise(void) {
    char ip[INET_ADDRSTRLEN];
    pthread_mutex_lock(&guard);
    strcpy(ip, wifi_ip);
    int client = !strcmp(mode, "client");
    pthread_mutex_unlock(&guard);
    if (strcmp(ip, published)) {
        clean_publication();
        strcpy(published, ip);
    }
    for (size_t i = 0; i < 3; i++)
        if (mdns[i] > 0 && waitpid(mdns[i], NULL, WNOHANG) == mdns[i]) mdns[i] = 0;
    int other_owner = 0;
    json_object *nodes = client && *ip ? discover(&other_owner) : json_object_new_array();
    pthread_mutex_lock(&guard);
    json_object_put(peers);
    peers = nodes;
    pthread_mutex_unlock(&guard);
    const char *fixed[] = {"/usr/bin/avahi-publish-address", "-R", hostname, ip, NULL};
    const char *shared[] = {"/usr/bin/avahi-publish-address", "-R", "codexlink.local", ip, NULL};
    char option[64], txt[24];
    snprintf(option, sizeof(option), "--host=%s", hostname);
    snprintf(txt, sizeof(txt), "id=%s", id);
    const char *service[] = {"/usr/bin/avahi-publish-service", option, hostname, "_codexlink._tcp", "80", txt, NULL};
    if (other_owner && mdns[1] > 0) {
        kill(mdns[1], SIGTERM);
        waitpid(mdns[1], NULL, 0);
        mdns[1] = 0;
    }
    if (*ip && mdns[0] <= 0) mdns[0] = publish(fixed);
    if (*ip && !other_owner && mdns[1] <= 0) mdns[1] = publish(shared);
    if (*ip && client && mdns[2] <= 0) mdns[2] = publish(service);
    pthread_mutex_lock(&guard);
    owner = mdns[1] > 0;
    pthread_mutex_unlock(&guard);
}

static int clear_config(void) {
    pthread_mutex_lock(&update_guard);
    json_object *current = settings_read(), *clean = default_settings(json_text(current, "HotspotPassword"));
    json_object_object_add(clean, "SavedWiFi", json_object_new_array());
    int result = save(clean);
    json_object_put(clean);
    json_object_put(current);
    pthread_mutex_unlock(&update_guard);
    if (!result) notify(CLEAR);
    return result;
}

static int connect_saved_wifi(const char *name) {
    pthread_mutex_lock(&update_guard);
    json_object *current = settings_read(), *list = saved_wifi(current);
    int result = 0;
    for (size_t i = 0; i < json_object_array_length(list); i++) {
        json_object *entry = json_object_array_get_idx(list,i);
        if (strcmp(json_text(entry,"SSID"),name)) continue;
        json_object *ordered = json_object_new_array();
        json_object_array_add(ordered,json_object_get(entry));
        for (size_t j = 0; j < json_object_array_length(list); j++)
            if (j != i) json_object_array_add(ordered,json_object_get(json_object_array_get_idx(list,j)));
        json_object *next = with_wifi(current,ordered);
        result = save(next) == 0 ? 1 : -1;
        json_object_put(next);
        if (result > 0) notify(CONNECT);
        break;
    }
    json_object_put(current);
    pthread_mutex_unlock(&update_guard);
    return result;
}

static int change_saved_password(const char *name, const char *password) {
    pthread_mutex_lock(&update_guard);
    json_object *current = settings_read(), *old = saved_wifi(current);
    json_object *updated = json_object_new_array();
    int found = 0;
    for (size_t i = 0; i < json_object_array_length(old); i++) {
        json_object *entry = json_object_array_get_idx(old,i);
        if (!strcmp(name,json_text(entry,"SSID"))) {
            json_object *copy = NULL;
            if (json_object_deep_copy(entry,&copy,NULL) < 0) { found = -1; break; }
            json_object_object_add(copy,"WiFiPassword",json_object_new_string(password));
            json_object_array_add(updated,copy);
            found = 1;
        } else json_object_array_add(updated,json_object_get(entry));
    }
    int result = found;
    if (found > 0) {
        json_object *next = with_wifi(current,updated);
        result = save(next) < 0 ? -1 : 1;
        json_object_put(next);
    } else json_object_put(updated);
    json_object_put(current);
    pthread_mutex_unlock(&update_guard);
    return result;
}

static int delete_wifi(const char *name) {
    pthread_mutex_lock(&update_guard);
    json_object *current = settings_read(), *old = saved_wifi(current);
    json_object *retained = json_object_new_array();
    int removed = 0;
    for (size_t i = 0; i < json_object_array_length(old); i++) {
        json_object *item = json_object_array_get_idx(old, i);
        if (!strcmp(name, json_text(item, "SSID"))) removed = 1;
        else json_object_array_add(retained, json_object_get(item));
    }
    json_object *next = with_wifi(current, retained);
    int result = !removed ? 0 : save(next) < 0 ? -1 : 1;
    if (result > 0) {
        pthread_mutex_lock(&guard);
        int active = !strcmp(name, connected_ssid) || !strcmp(mode, "connecting") || (requests & CONNECT);
        int empty = json_object_array_length(retained) == 0;
        json_object_object_del(probe_results, name);
        pthread_mutex_unlock(&guard);
        if (empty) notify(CLEAR);
        else if (active) notify(CONNECT);
    }
    json_object_put(next);
    json_object_put(current);
    pthread_mutex_unlock(&update_guard);
    return result;
}

static void *network_main(void *ignored) {
    (void)ignored;
    char active[64];
    int present = inspect(active);
    if (present && !strcmp(active, STA)) {
        const char *args[] = {NM, "--escape", "no", "-g", "802-11-wireless.ssid", "connection", "show", "uuid", STA_ID, NULL};
        char name[64] = "";
        if (!run(args, NULL, name, sizeof(name), 3)) set_connected(name);
        state("client", "已连接到 Wi-Fi");
        scan_cached();
    }
    else if (present && !strcmp(active, AP)) state("hotspot", "配置热点已开启");
    else connect_wifi(0);
    for (;;) {
        advertise();
        pthread_mutex_lock(&guard);
        struct timespec timeout;
        clock_gettime(CLOCK_MONOTONIC, &timeout);
        timeout.tv_sec += 10;
        while (!requests && !stopping &&
               pthread_cond_clockwait(&queue, &guard, CLOCK_MONOTONIC, &timeout) == 0) {}
        unsigned pending = requests;
        requests = 0;
        int stop = stopping, hot = !strcmp(mode, "hotspot");
        pthread_mutex_unlock(&guard);
        if (stop) break;
        if (pending) usleep(250000);
        if (pending & CLEAR) {
            unlink("/etc/NetworkManager/system-connections/" STA ".nmconnection");
            const char *reload[] = {NM, "connection", "reload", NULL};
            run(reload, NULL, NULL, 0, 4);
            if (!hot) disconnect_wifi();
        }
        if ((pending & CONNECT) || ((pending & CLEAR) && !hot)) connect_wifi(0);
        else if (!pending) {
            int has_ip = inspect(active);
            if (hot && has_ip && !strcmp(active, AP)) connect_wifi(1);
            else if (!has_ip && (!hot || retry_hotspot_now())) connect_wifi(0);
        } else if ((pending & HOTSPOT) && hot) hotspot();
        if (pending & SCAN) {
            pthread_mutex_lock(&guard);
            hot = !strcmp(mode, "hotspot");
            pthread_mutex_unlock(&guard);
            if (hot) disconnect_wifi();
            scan_saved();
            if (hot) hotspot();
        }
    }
    clean_publication();
    return NULL;
}

static int open_button(void) {
    glob_t candidates = {0};
    int fd = -1;
    if (!glob("/sys/class/input/event*/device/name", 0, NULL, &candidates)) {
        for (size_t i = 0; i < candidates.gl_pathc; i++) {
            char label[80], *path = candidates.gl_pathv[i];
            FILE *file = fopen(path, "r");
            if (!file) continue;
            int found = fgets(label, sizeof(label), file) && !strcmp(label, "GPIO Buttons\n");
            fclose(file);
            if (!found) continue;
            char node[64];
            if (sscanf(path, "/sys/class/input/%63[^/]", node) != 1) continue;
            char device[80];
            snprintf(device, sizeof(device), "/dev/input/%s", node);
            fd = open(device, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd >= 0) break;
        }
    }
    globfree(&candidates);
    return fd;
}

static void *button_main(void *ignored) {
    (void)ignored;
    int fd = -1, count = 0;
    int64_t down = 0, first = 0, last = 0;
    for (;;) {
        pthread_mutex_lock(&guard);
        int stop = stopping;
        pthread_mutex_unlock(&guard);
        if (stop) break;
        if (fd < 0) fd = open_button();
        if (fd < 0) { sleep(1); continue; }
        struct pollfd event = {.fd = fd, .events = POLLIN};
        if (poll(&event, 1, 1000) <= 0) continue;
        struct { int64_t sec, usec; uint16_t type, key; int32_t value; } frame;
        if (read(fd, &frame, sizeof(frame)) != sizeof(frame)) {
            close(fd); fd = -1; continue;
        }
        if (frame.type != 1 || frame.key != 0x198) continue;
        int64_t when = frame.sec * 1000000 + frame.usec;
        if (frame.value == 1) down = when;
        else if (frame.value == 0 && down) {
            int64_t held = when - down;
            down = 0;
            if (held < 0 || held > 800000) { count = 0; continue; }
            if (count && when >= last && when - last < 35000) continue;
            if (!count || when < last || when - first > 2000000) { count = 0; first = when; }
            last = when;
            if (++count == 3) { count = 0; clear_config(); }
        }
    }
    if (fd >= 0) close(fd);
    return NULL;
}

int device_start(void) {
    FILE *file = fopen("/etc/codexlink-id", "r");
    if (!file) return -1;
    int valid = fscanf(file, "%8[0-9a-f]", id) == 1 && strlen(id) == 8;
    fclose(file);
    if (!valid) return -1;
    snprintf(ssid, sizeof(ssid), "CodexLink-%s", id+4);
    snprintf(hostname, sizeof(hostname), "codexlink-%s.local", id+4);
    char password[24], path[PATH_MAX];
    snprintf(password, sizeof(password), "codex.%s", id+4);
    if (!state_path(path, sizeof(path), "settings.json")) return -1;
    settings = json_object_from_file(path);
    if (!json_object_is_type(settings, json_type_object)) {
        json_object_put(settings);
        settings = default_settings(password);
    }
    if (!json_object_is_type(saved_wifi(settings), json_type_array)) {
        json_object *saved = json_object_new_array();
        if (*json_text(settings, "SSID")) json_object_array_add(saved, wifi_profile(settings));
        json_object_object_add(settings, "SavedWiFi", saved);
    }
    probe_results = json_object_new_object();
    networks = json_object_new_array();
    peers = json_object_new_array();
    if (!fixture_mode) {
        if (pthread_create(&worker, NULL, network_main, NULL) != 0) return -1;
        worker_started = 1;
        if (pthread_create(&button_worker, NULL, button_main, NULL) == 0) button_started = 1;
    }
    return 0;
}

void device_stop(void) {
    pthread_mutex_lock(&guard);
    stopping = 1;
    pthread_cond_signal(&queue);
    pthread_mutex_unlock(&guard);
    if (worker_started) pthread_join(worker, NULL);
    if (button_started) pthread_join(button_worker, NULL);
    json_object_put(settings);
    json_object_put(networks);
    json_object_put(peers);
    json_object_put(probe_results);
}

static json_object *hotspot_clients(void) {
    json_object *clients = json_object_new_array();
    FILE *leases = fopen("/var/lib/misc/dnsmasq.leases", "r");
    if (!leases) return clients;
    char line[512];
    time_t now = time(NULL);
    struct in_addr gateway;
    inet_pton(AF_INET, AP_ADDRESS, &gateway);
    while (fgets(line, sizeof(line), leases)) {
        char mac[18], ip[INET_ADDRSTRLEN], hostname[256];
        struct in_addr address;
        long long expires;
        if (sscanf(line, "%lld %17s %15s %255s", &expires, mac, ip, hostname) != 4 ||
            (expires && expires <= now) || inet_pton(AF_INET, ip, &address) != 1 ||
            ((address.s_addr ^ gateway.s_addr) & htonl(0xffffff00u)) != 0) continue;
        json_object *entry = json_object_new_object();
        json_object_object_add(entry,"name",json_object_new_string(strcmp(hostname,"*") ? hostname : ""));
        json_object_object_add(entry,"ip",json_object_new_string(ip));
        json_object_object_add(entry,"mac",json_object_new_string(mac));
        json_object_array_add(clients,entry);
    }
    fclose(leases);
    return clients;
}

static int status_json(struct mg_connection *conn) {
    json_object *result = json_object_new_object();
    const char *names[] = {"SSID", "Address", "Gateway", "DNS", NULL};
    const char *aliases[] = {"ssid", "address", "gateway", "dns"};
    pthread_mutex_lock(&guard);
    for (size_t i = 0; names[i]; i++) json_object_object_add(result, aliases[i], json_object_new_string(json_text(settings, names[i])));
    json_object *hidden = NULL;
    (void)json_object_object_get_ex(settings, "Hidden", &hidden);
    json_object_object_add(result, "hidden", json_object_new_boolean(json_object_get_boolean(hidden)));
    json_object_object_add(result, "mode", json_object_new_string(mode));
    int hotspot_mode = !strcmp(mode, "hotspot");
    json_object_object_add(result, "message", json_object_new_string(message));
    json_object_object_add(result, "ip", json_object_new_string(wifi_ip));
    json_object_object_add(result, "networks", json_object_get(networks));
    json_object_object_add(result, "connectedSSID", json_object_new_string(connected_ssid));
    json_object_object_add(result, "scanStatus", json_object_new_string(scan_status));
    json_object *saved = saved_wifi(settings), *summaries = json_object_new_array();
    for (size_t i = 0; i < json_object_array_length(saved); i++) {
        json_object *item = json_object_new_object(), *detected = NULL;
        const char *name = json_text(json_object_array_get_idx(saved, i), "SSID");
        json_object_object_add(item, "SSID", json_object_new_string(name));
        if (json_object_object_get_ex(probe_results, name, &detected))
            json_object_object_add(item, "detected", json_object_new_boolean(json_object_get_boolean(detected)));
        json_object_array_add(summaries, item);
    }
    json_object_object_add(result, "savedWiFi", summaries);
    json_object *listed = json_tokener_parse(json_object_to_json_string(peers));
    if (wifi_ip[0]) {
        json_object *self = json_object_new_object();
        json_object_object_add(self, "ID", json_object_new_string(id));
        json_object_object_add(self, "Host", json_object_new_string(hostname));
        json_object_object_add(self, "IP", json_object_new_string(wifi_ip));
        json_object_array_add(listed, self);
    }
    pthread_mutex_unlock(&guard);
    json_object_object_add(result, "peers", listed);
    json_object_object_add(result, "hotspotSSID", json_object_new_string(ssid));
    json_object_object_add(result, "hotspotGateway", json_object_new_string(AP_ADDRESS));
    if (hotspot_mode) json_object_object_add(result, "hotspotClients", hotspot_clients());
    json_object_object_add(result, "shared", json_object_new_string("codexlink.local"));
    json_object_object_add(result, "viaUSB", json_object_new_boolean(codexlink_local_interface(conn) == USB_LAN_ACCESS));
    json_object_object_add(result, "fixed", json_object_new_string(hostname));
    return response_json(conn, 200, result);
}

static int tunnel_command(const char *action, const char *option) {
    const char *args[] = {"/usr/bin/systemctl", action, option, option ? TUNNEL : NULL, NULL};
    if (!option) args[2] = TUNNEL;
    return run(args, NULL, NULL, 0, 12);
}

static const char *tunnel_state(void) {
    if (access("/usr/local/bin/cloudflared", X_OK)) return "unavailable";
    const char *args[] = {"/usr/bin/systemctl", "is-active", TUNNEL, NULL};
    char output[32] = "";
    if (run(args, NULL, output, sizeof(output), 2) == 0)
        return http_status("127.0.0.1", 39149, "/ready", NULL, 0) == 200 ? "connected" : "connecting";
    if (!strcmp(output, "failed")) return "failed";
    if (!strcmp(output, "activating")) return "activating";
    return "stopped";
}

static json_object *tunnel_routes(void) {
    json_object *routes = json_object_new_array();
    char *body = malloc(32768);
    if (!body) return routes;
    json_object *document = http_status("127.0.0.1", 39149, "/config", body, 32768) == 200 ?
                            json_tokener_parse(body) : NULL;
    free(body);
    json_object *config = NULL, *ingress = NULL;
    if (json_object_object_get_ex(document, "config", &config) &&
        json_object_object_get_ex(config, "ingress", &ingress) &&
        json_object_is_type(ingress, json_type_array)) {
        for (size_t i = 0; i < json_object_array_length(ingress); i++) {
            json_object *rule = json_object_array_get_idx(ingress, i);
            const char *host = json_text(rule, "hostname");
            const char *domain = !strncmp(host, "*.", 2) ? host+2 : host;
            const char *service = json_text(rule, "service"), *path = json_text(rule, "path");
            if (!*domain || strlen(domain) > 253 ||
                strspn(domain,"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz.-") != strlen(domain) ||
                !*service || strpbrk(service,"@?#")) continue;
            int management = host == domain && (!*path || !strcmp(path,"/")) &&
                             (!strcmp(service,"https://localhost:443") || !strcmp(service,"https://localhost") ||
                              !strcmp(service,"https://127.0.0.1:443") || !strcmp(service,"https://127.0.0.1") ||
                              !strcmp(service,"https://[::1]:443") || !strcmp(service,"https://[::1]"));
            json_object *route = json_object_new_object();
            json_object_object_add(route,"hostname",json_object_new_string(host));
            json_object_object_add(route,"service",json_object_new_string(service));
            json_object_object_add(route,"path",json_object_new_string(path));
            json_object_object_add(route,"management",json_object_new_boolean(management));
            json_object_array_add(routes,route);
        }
    }
    json_object_put(document);
    return routes;
}

static int numeric_host(const char *host) {
    char address[INET6_ADDRSTRLEN];
    struct in_addr v4;
    struct in6_addr v6;
    const char *start = host;
    size_t length;
    if (*start == '[') {
        start++;
        const char *end = strchr(start, ']');
        if (!end || (end[1] && end[1] != ':')) return 0;
        length = (size_t)(end - start);
    } else {
        length = strcspn(start, ":");
    }
    if (!length || length >= sizeof(address)) return 0;
    memcpy(address, start, length);
    address[length] = 0;
    return inet_pton(AF_INET, address, &v4) == 1 || inet_pton(AF_INET6, address, &v6) == 1;
}

static void chooser_link(FILE *page, const char *host) {
    fprintf(page, "<a href=\"https://%s/\"><strong>CodexLink-%.*s</strong><small>%s</small>"
                  "<span aria-hidden=\"true\">&rsaquo;</span></a>", host, 4, host + 10, host);
}

int device_navigation(struct mg_connection *conn, int network) {
    const struct mg_request_info *req = mg_get_request_info(conn);
    const char *path = req->local_uri, *host = mg_get_header(conn, "Host");
    if (!host || (strcmp(req->request_method, "GET") && strcmp(req->request_method, "HEAD"))) return 0;
    int home = !strcmp(path, "/"), listing = !strcmp(path, "/devices");
    if (!home && !listing && strcmp(path, "/login")) return 0;

    pthread_mutex_lock(&guard);
    int wifi = network == WIFI_LAN_ACCESS && !strcmp(mode, "client");
    int multiple = wifi && json_object_array_length(peers) > 0;
    int shared = !strcasecmp(host, "codexlink.local") || !strcasecmp(host, "codexlink.local:80") ||
                 !strcasecmp(host, "codexlink.local:443") || !strcasecmp(host, "codexlink.local.");
    if (!listing && (wifi || network == USB_LAN_ACCESS) && numeric_host(host)) {
        pthread_mutex_unlock(&guard);
        char location[128];
        snprintf(location, sizeof(location), "Location: https://%s%s\r\n",
                 multiple ? hostname : "codexlink.local", path);
        return reply(conn, 307, "text/plain", location, NULL, 0);
    }
    if (wifi && shared && listing && !multiple) {
        pthread_mutex_unlock(&guard);
        return reply(conn, 307, "text/plain", "Location: https://codexlink.local/\r\n", NULL, 0);
    }
    if (wifi && shared && (listing || (home && multiple)) && (!req->is_ssl || !listing)) {
        pthread_mutex_unlock(&guard);
        return reply(conn, 307, "text/plain", "Location: https://codexlink.local/devices\r\n", NULL, 0);
    }
    if (!wifi || !shared || !listing) {
        pthread_mutex_unlock(&guard);
        return 0;
    }

    char *html = NULL;
    size_t length = 0;
    FILE *page = open_memstream(&html, &length);
    if (!page) { pthread_mutex_unlock(&guard); return 0; }
    fputs("<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
          "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
          "<title>CodexLink · 选择设备</title>"
          "<link rel=\"stylesheet\" href=\"/assets/theme.css\"><style>"
          "html,body{height:100%;overflow:hidden;overscroll-behavior:none}"
          "body{height:100vh;height:100dvh;display:flex;flex-direction:column}"
          ".device-heading{flex:none;background:#12352a;color:#fff;"
          "padding:clamp(13px,3vh,23px) max(18px,calc((100vw - 630px)/2))}"
          "main{flex:1;min-height:0;padding:clamp(8px,2vw,20px);overflow:hidden}"
          ".device-card{height:100%;display:flex;flex-direction:column;overflow:hidden;"
          "background:#fff;border:1px solid #d8e6de;border-radius:13px}"
          ".device-list{flex:1;min-height:0;overflow:auto;overscroll-behavior:contain;"
          "padding:8px clamp(14px,3vw,23px)}"
          ".device-list a{display:grid;grid-template-columns:minmax(0,1fr) auto;"
          "align-items:center;gap:2px 12px;padding:10px 4px;color:#126348;"
          "border-bottom:1px solid #e0eae4;text-decoration:none;overflow-wrap:anywhere}"
          ".device-list a:last-child{border-bottom:0}"
          ".device-list a:hover{background:#eef4f1}"
          ".device-list span{grid-column:2;grid-row:1/3;font-size:22px}"
          "</style></head><body>"
          "<header class=\"device-heading\"><h1 id=\"title\">选择 CodexLink 设备</h1></header>"
          "<main><section class=\"device-card\" aria-labelledby=\"title\">"
          "<nav class=\"device-list\" aria-label=\"设备列表\">", page);
    chooser_link(page, hostname);
    for (size_t i = 0; i < json_object_array_length(peers); i++)
        chooser_link(page, json_text(json_object_array_get_idx(peers, i), "Host"));
    pthread_mutex_unlock(&guard);
    fputs("</nav></section></main></body></html>", page);
    fclose(page);
    int result = reply(conn, 200, "text/html; charset=utf-8", "", html, length);
    free(html);
    return result;
}

static int change_tunnel(struct mg_connection *conn, json_object *form) {
    const char *action = json_text(form, "Action"), *token = json_text(form, "Token");
    char save_path[PATH_MAX];
    if (!state_path(save_path, sizeof(save_path), "cloudflared-token")) return failure(conn, 500, "无法更新隧道");
    pthread_mutex_lock(&tunnel_guard);
    int code = 204;
    int start = !strcmp(action, "start");
    if (start || !strcmp(action, "save")) {
        if (start && access("/usr/local/bin/cloudflared", X_OK)) code = 503;
        else if (*token) {
            unsigned char decoded[3073];
            int size = base64_decode(decoded, token, sizeof(decoded)-1);
            json_object *data = NULL;
            if (size > 0 && strlen(token) <= 4096) { decoded[size] = 0; data = json_tokener_parse((char *)decoded); }
            if (!data || !*json_text(data, "a") || !*json_text(data, "t") || !*json_text(data, "s")) code = 400;
            else if (write_atomic(save_path, token, strlen(token)) < 0) code = 500;
            if (data) json_object_put(data);
        } else if (!start || access(save_path, F_OK)) code = 400;
        if (code == 204 && !fixture_mode) {
            if (start && (tunnel_command("enable", NULL) || tunnel_command("restart", NULL))) code = 500;
            if (!start && tunnel_command("try-restart", NULL)) code = 500;
        }
    } else if (!strcmp(action, "stop") || !strcmp(action, "forget")) {
        if (!fixture_mode && tunnel_command("disable", "--now")) code = 500;
        if (code == 204 && !strcmp(action, "forget") && unlink(save_path) < 0 && errno != ENOENT) code = 500;
    } else code = 400;
    pthread_mutex_unlock(&tunnel_guard);
    return code == 204 ? reply(conn, code, "application/json", "", NULL, 0) :
           failure(conn, code, code == 400 ? "请输入有效的 Tunnel Token 或操作" : "无法更新隧道服务");
}

int device_handle(struct mg_connection *conn) {
    const struct mg_request_info *req = mg_get_request_info(conn);
    const char *path = req->local_uri, *method = req->request_method;
    int get = !strcmp(method, "GET");
    if (!req->is_ssl) {
        if (get && !strcmp(path, "/codexlink-health")) {
            json_object *health = json_object_new_object();
            json_object_object_add(health, "ID", json_object_new_string(id));
            pthread_mutex_lock(&guard);
            json_object_object_add(health, "Owner", json_object_new_boolean(owner));
            pthread_mutex_unlock(&guard);
            return response_json(conn, 200, health);
        }
        if (!get && strcmp(method, "HEAD")) return failure(conn, 404, "页面不存在");
        const char *host = mg_get_header(conn, "Host");
        if (!host || !*host || strlen(host) > 180 ||
            strspn(host, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-:[]") != strlen(host))
            return failure(conn, 400, "主机名无效");
        char location[256];
        snprintf(location, sizeof(location), "Location: https://%s/\r\n", host);
        return reply(conn, 307, "application/json", location, NULL, 0);
    }
    if (get) {
        if (!strcmp(path, "/api/status")) return status_json(conn);
        if (!strcmp(path, "/api/services")) {
            json_object *result = json_object_new_object();
            char name[32] = "";
            auth_name(name, sizeof(name));
                json_object_object_add(result, "username", json_object_new_string(name));
            json_object_object_add(result, "webdav", json_object_new_boolean(exists("webdav-enabled")));
            const char *tunnel = tunnel_state();
            json_object_object_add(result, "tunnel", json_object_new_string(tunnel));
            if (!strcmp(tunnel,"connected") || !strcmp(tunnel,"connecting"))
                json_object_object_add(result, "tunnelRoutes", tunnel_routes());
            json_object_object_add(result, "tokenSaved", json_object_new_boolean(exists("cloudflared-token")));
            return response_json(conn, 200, result);
        }
        if (!strcmp(path, "/api/services/proxy")) {
            json_object *result = json_object_from_file("/var/lib/mihomo-gateway/state.json");
            if (!result) result = json_object_new_object();
            {
                json_object_object_add(result, "endpoint", json_object_new_string("127.0.0.1:7890"));
            }
            json_object_object_add(result, "running", json_object_new_boolean(!access("/run/mihomo/controller.sock", F_OK)));
            json_object *node_status = json_object_from_file("/var/lib/mihomo-gateway/nodes.json");
            if (node_status) json_object_object_add(result, "nodeStatus", node_status);
            return response_json(conn, 200, result);
        }
    }
    if (strcmp(method, "POST")) return failure(conn, 404, "页面不存在");
    if (!strcmp(path, "/api/scan")) { notify(SCAN); return reply(conn, 202, "application/json", "", NULL, 0); }
    if (!strcmp(path, "/api/wifi/clear"))
        return clear_config() == 0 ? reply(conn, 202, "application/json", "", NULL, 0) : failure(conn, 500, "保存失败");
    if (strcmp(path, "/api/wifi") && strcmp(path, "/api/wifi/delete") && strcmp(path, "/api/wifi/connect") &&
        strcmp(path, "/api/wifi/password") && strcmp(path, "/api/hotspot") &&
        strcmp(path, "/api/services/webdav") && strcmp(path, "/api/services/tunnel"))
        return failure(conn, 404, "页面不存在");
    json_object *form = request_json(conn);
    if (!form) return failure(conn, 400, "请求格式无效");
    int result;
    if (!strcmp(path, "/api/wifi/delete") || !strcmp(path,"/api/wifi/connect")) {
        const char *name = json_text(form, "SSID");
        int changed = !*name ? 0 : !strcmp(path,"/api/wifi/connect") ? connect_saved_wifi(name) : delete_wifi(name);
        result = changed > 0 ? reply(conn, 202, "application/json", "", NULL, 0) :
            failure(conn, changed < 0 ? 500 : 404, changed < 0 ? "保存失败" : "找不到此 Wi-Fi");
    } else if (!strcmp(path, "/api/wifi/password")) {
        const char *name = json_text(form,"SSID"), *password = json_text(form,"WiFiPassword");
        json_object *field = NULL;
        if (!*name || !json_object_object_get_ex(form,"WiFiPassword",&field) ||
            !json_object_is_type(field,json_type_string) || (*password && !valid_password(password,1)))
            result = failure(conn,400,"请输入有效的 Wi-Fi 密码，开放网络可留空");
        else {
            int changed = change_saved_password(name,password);
            result = changed > 0 ? reply(conn,204,"application/json","",NULL,0) :
                failure(conn,changed < 0 ? 500 : 404,changed < 0 ? "保存失败" : "找不到此 Wi-Fi");
        }
    } else if (!strcmp(path, "/api/services/tunnel")) result = change_tunnel(conn, form);
    else if (!strcmp(path, "/api/services/webdav")) {
        json_object *enabled;
        char flag[PATH_MAX];
        if (!json_object_object_get_ex(form, "Enabled", &enabled) || !json_object_is_type(enabled, json_type_boolean) ||
            !state_path(flag, sizeof(flag), "webdav-enabled")) result = failure(conn, 400, "开关格式无效");
        else {
            int ok = json_object_get_boolean(enabled) ? write_atomic(flag, "", 0) == 0 : unlink(flag) == 0 || errno == ENOENT;
            result = ok ? reply(conn, 204, "application/json", "", NULL, 0) : failure(conn, 500, "无法保存 WebDAV 设置");
        }
    } else {
        pthread_mutex_lock(&update_guard);
        json_object *current = settings_read();
        int saved = 0, hot = !strcmp(path, "/api/hotspot");
        if (hot) {
            const char *password = json_text(form, "Password");
            if (valid_password(password, 0)) {
                json_object *copy = json_tokener_parse(json_object_to_json_string(current));
                json_object_object_add(copy, "HotspotPassword", json_object_new_string(password));
                saved = save(copy) == 0 ? 1 : -1;
                json_object_put(copy);
            }
        } else {
            const char *name = json_text(form, "SSID"), *password = json_text(form, "WiFiPassword");
            if (*name && strlen(name) <= 32 && !strpbrk(name, "\r\n") && (!*password || valid_password(password, 1)) &&
                validate_address(json_text(form, "Address"), json_text(form, "Gateway")) && validate_dns(json_text(form, "DNS"))) {
                json_object *entry = default_settings("");
                const char *keys[] = {"SSID", "WiFiPassword", "Address", "DNS", "Gateway", NULL};
                for (const char **key = keys; *key; key++) json_object_object_add(entry, *key, json_object_new_string(json_text(form, *key)));
                json_object *hidden;
                if (json_object_object_get_ex(form, "Hidden", &hidden) && json_object_is_type(hidden, json_type_boolean))
                    json_object_object_add(entry, "Hidden", json_object_get(hidden));
                json_object *list = json_object_new_array(), *old = saved_wifi(current);
                json_object_array_add(list, entry);
                for (size_t i = 0; i < json_object_array_length(old); i++) {
                    json_object *item = json_object_array_get_idx(old, i);
                    if (strcmp(name, json_text(item, "SSID"))) json_object_array_add(list, json_object_get(item));
                }
                json_object *next = with_wifi(current, list);
                saved = save(next) == 0 ? 1 : -1;
                json_object_put(next);
            }
        }
        json_object_put(current);
        pthread_mutex_unlock(&update_guard);
        if (saved > 0) {
            notify(hot ? HOTSPOT : CONNECT);
            result = reply(conn, 202, "application/json", "", NULL, 0);
        } else result = failure(conn, saved < 0 ? 500 : 400, saved < 0 ? "保存失败" : "无线网络配置无效");
    }
    json_object_put(form);
    return result;
}
