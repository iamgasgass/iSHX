//
//  ISHXOffloads.m
//  iSHX
//
//  See ISHXOffloads.h.
//

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <UserNotifications/UserNotifications.h>

#import "ISHXOffloads.h"
#import "NativeOffloadUtils.h"
#import "Minis-Swift.h"
#include "kernel/native_offload.h"
#include "WASM/rsw_runtime.h"

#include <arpa/inet.h>
#include <dns_sd.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdatomic.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <unistd.h>

// iSH kernel (kernel/uname.c): the guest's hostname, NULL = the device's.
extern const char *uname_hostname_override;

// Swift (ISHX/Bonjour/PeerBridge.swift).
extern int ishx_bonjour_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd);

static NSString *const ISHX_ILOADERX_IPA =
    @"https://github.com/iamgasgass/iLoaderX/releases/latest/download/iLoaderX.ipa";

// ============================================================================
// minis-bonjour
// ============================================================================

static int bonjour_handler(int argc, char **argv, int in_fd, int out_fd, int err_fd) {
    @autoreleasepool {
        return ishx_bonjour_main(argc, argv, in_fd, out_fd, err_fd);
    }
}

// ============================================================================
// ifconfig
// ============================================================================

static const char *const IFCONFIG_HELP =
    "ifconfig - this device's network interfaces (iSHX)\n"
    "\n"
    "USAGE:\n"
    "  ifconfig            every interface that is up\n"
    "  ifconfig -a         every interface\n"
    "  ifconfig -l         interface names on one line\n"
    "  ifconfig <name>     one interface, e.g. en0 (Wi-Fi)\n"
    "\n"
    "Read-only: iOS lets no app change interfaces. The format is the BSD one\n"
    "macOS and rootshell print, so `ifconfig en0 > ifconfig.txt` works for\n"
    "programs written for them (siboot-pair.wasm).\n";

typedef struct ifc_entry {
    char name[IFNAMSIZ];
    unsigned flags;
    NSMutableArray<NSString *> *lines;
} ifc_entry;

static void ifc_flags(unsigned f, char *out, size_t len) {
    static const struct { unsigned bit; const char *name; } names[] = {
        { IFF_UP, "UP" }, { IFF_BROADCAST, "BROADCAST" }, { IFF_DEBUG, "DEBUG" },
        { IFF_LOOPBACK, "LOOPBACK" }, { IFF_POINTOPOINT, "POINTOPOINT" },
        { IFF_NOTRAILERS, "SMART" }, { IFF_RUNNING, "RUNNING" }, { IFF_NOARP, "NOARP" },
        { IFF_PROMISC, "PROMISC" }, { IFF_ALLMULTI, "ALLMULTI" }, { IFF_OACTIVE, "OACTIVE" },
        { IFF_SIMPLEX, "SIMPLEX" }, { IFF_MULTICAST, "MULTICAST" },
    };
    size_t o = (size_t)snprintf(out, len, "flags=%x<", f);
    bool first = true;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]) && o < len; i++) {
        if (!(f & names[i].bit)) continue;
        o += (size_t)snprintf(out + o, len - o, "%s%s", first ? "" : ",", names[i].name);
        first = false;
    }
    if (o < len) snprintf(out + o, len - o, ">");
}

static int ifc_mtu(const char *name) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strlcpy(ifr.ifr_name, name, sizeof(ifr.ifr_name));
    int mtu = ioctl(s, SIOCGIFMTU, &ifr) == 0 ? ifr.ifr_mtu : -1;
    close(s);
    return mtu;
}

static int ifconfig_handler(int argc, char **argv, int in_fd, int out_fd, int err_fd) {
    (void)in_fd;
    @autoreleasepool {
        bool all = false, list = false;
        const char *only = NULL;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "-a") == 0) all = true;
            else if (strcmp(argv[i], "-l") == 0) list = true;
            else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
                dprintf(err_fd, "%s", IFCONFIG_HELP);
                return 0;
            } else if (argv[i][0] == '-') {
                dprintf(err_fd, "ifconfig: unknown option %s\n%s", argv[i], IFCONFIG_HELP);
                return 1;
            } else if (!only) {
                only = argv[i];
            } else {
                dprintf(err_fd, "ifconfig: iOS doesn't let apps change interfaces (read-only)\n");
                return 1;
            }
        }

        struct ifaddrs *ifs = NULL;
        if (getifaddrs(&ifs) != 0) {
            dprintf(err_fd, "ifconfig: getifaddrs: %s\n", strerror(errno));
            return 1;
        }
        NSMutableArray<NSString *> *order = [NSMutableArray array];
        NSMutableDictionary<NSString *, NSValue *> *byName = [NSMutableDictionary dictionary];
        NSMutableDictionary<NSString *, NSMutableArray<NSString *> *> *lines = [NSMutableDictionary dictionary];
        NSMutableDictionary<NSString *, NSNumber *> *flags = [NSMutableDictionary dictionary];
        for (struct ifaddrs *a = ifs; a; a = a->ifa_next) {
            NSString *name = @(a->ifa_name);
            if (!lines[name]) {
                [order addObject:name];
                lines[name] = [NSMutableArray array];
                flags[name] = @(a->ifa_flags);
            }
            if (!a->ifa_addr) continue;
            char addr[INET6_ADDRSTRLEN] = "", mask[INET6_ADDRSTRLEN] = "", extra[INET6_ADDRSTRLEN] = "";
            if (a->ifa_addr->sa_family == AF_INET) {
                inet_ntop(AF_INET, &((struct sockaddr_in *)a->ifa_addr)->sin_addr, addr, sizeof(addr));
                uint32_t m = a->ifa_netmask ? ntohl(((struct sockaddr_in *)a->ifa_netmask)->sin_addr.s_addr) : 0;
                NSMutableString *line = [NSMutableString stringWithFormat:@"\tinet %s netmask 0x%08x", addr, m];
                if ((a->ifa_flags & IFF_BROADCAST) && a->ifa_dstaddr) {
                    inet_ntop(AF_INET, &((struct sockaddr_in *)a->ifa_dstaddr)->sin_addr, extra, sizeof(extra));
                    [line appendFormat:@" broadcast %s", extra];
                } else if ((a->ifa_flags & IFF_POINTOPOINT) && a->ifa_dstaddr) {
                    inet_ntop(AF_INET, &((struct sockaddr_in *)a->ifa_dstaddr)->sin_addr, extra, sizeof(extra));
                    line = [NSMutableString stringWithFormat:@"\tinet %s --> %s netmask 0x%08x", addr, extra, m];
                }
                [lines[name] addObject:line];
            } else if (a->ifa_addr->sa_family == AF_INET6) {
                struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)a->ifa_addr;
                inet_ntop(AF_INET6, &in6->sin6_addr, addr, sizeof(addr));
                int prefix = 0;
                if (a->ifa_netmask) {
                    const uint8_t *b = ((struct sockaddr_in6 *)a->ifa_netmask)->sin6_addr.s6_addr;
                    for (int i = 0; i < 16; i++) for (int k = 7; k >= 0; k--) if (b[i] & (1 << k)) prefix++;
                }
                (void)mask;
                if (IN6_IS_ADDR_LINKLOCAL(&in6->sin6_addr)) {
                    [lines[name] addObject:[NSString stringWithFormat:@"\tinet6 %s%%%@ prefixlen %d scopeid 0x%x",
                                            addr, name, prefix, in6->sin6_scope_id]];
                } else {
                    [lines[name] addObject:[NSString stringWithFormat:@"\tinet6 %s prefixlen %d", addr, prefix]];
                }
            }
        }
        freeifaddrs(ifs);
        (void)byName;

        if (list) {
            NSMutableArray *names = [NSMutableArray array];
            for (NSString *n in order) {
                if (all || ([flags[n] unsignedIntValue] & IFF_UP)) [names addObject:n];
            }
            dprintf(out_fd, "%s\n", [[names componentsJoinedByString:@" "] UTF8String]);
            return 0;
        }

        bool found = false;
        NSMutableString *out = [NSMutableString string];
        for (NSString *n in order) {
            unsigned f = [flags[n] unsignedIntValue];
            if (only) {
                if (strcmp(only, n.UTF8String) != 0) continue;
            } else if (!all && !(f & IFF_UP)) {
                continue;
            }
            found = true;
            char fl[256];
            ifc_flags(f, fl, sizeof(fl));
            int mtu = ifc_mtu(n.UTF8String);
            if (mtu > 0) [out appendFormat:@"%@: %s mtu %d\n", n, fl, mtu];
            else [out appendFormat:@"%@: %s\n", n, fl];
            for (NSString *l in lines[n]) [out appendFormat:@"%@\n", l];
            [out appendFormat:@"\tstatus: %s\n", (f & IFF_RUNNING) ? "active" : "inactive"];
        }
        if (only && !found) {
            dprintf(err_fd, "ifconfig: interface %s does not exist\n", only);
            return 1;
        }
        NSData *d = [out dataUsingEncoding:NSUTF8StringEncoding];
        if (d.length) write(out_fd, d.bytes, d.length);
        return 0;
    }
}

// ============================================================================
// *.wasm — host side of the rootshell-compatible runtime
// ============================================================================

// Bonjour: DNSServiceRegister, the same service an NWListener.Service would
// publish, pointing at the port the program listens on.

typedef struct ishx_advert {
    DNSServiceRef ref;
    dispatch_semaphore_t done;
    _Atomic int answered;
    DNSServiceErrorType error;
} ishx_advert;

static dispatch_queue_t ishx_dnssd_queue(void) {
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ q = dispatch_queue_create("com.iamgasgass.ishx.dnssd", DISPATCH_QUEUE_SERIAL); });
    return q;
}

static void ishx_register_reply(DNSServiceRef ref, DNSServiceFlags flags, DNSServiceErrorType error,
                                const char *name, const char *type, const char *domain, void *ctx) {
    (void)ref; (void)flags; (void)name; (void)type; (void)domain;
    ishx_advert *a = ctx;
    if (atomic_exchange(&a->answered, 1) == 0) {
        a->error = error;
        dispatch_semaphore_signal(a->done);
    }
}

static const char *dnssd_error_text(DNSServiceErrorType e) {
    switch (e) {
    case kDNSServiceErr_PolicyDenied:
        return "iOS refused local network access. Allow it in Settings › Privacy & Security › Local Network › iSHX, then run this again";
    case kDNSServiceErr_NoAuth:
        return "this Bonjour type isn't declared in iSHX's Info.plist (NSBonjourServices)";
    case kDNSServiceErr_NameConflict:
        return "the name is already taken on this network";
    case kDNSServiceErr_BadParam:
        return "the service type or name was refused";
    default:
        return "the system's Bonjour service refused the registration";
    }
}

static void *ishx_wasm_advertise(void *ctx, const char *instance, const char *type, uint16_t port,
                                 const uint8_t *txt, uint16_t txt_len, char *err, size_t err_len) {
    (void)ctx;
    ishx_advert *a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    a->done = dispatch_semaphore_create(0);
    DNSServiceErrorType e = DNSServiceRegister(&a->ref, 0, kDNSServiceInterfaceIndexAny, instance, type,
                                               NULL, NULL, htons(port), txt_len, txt,
                                               ishx_register_reply, a);
    if (e == kDNSServiceErr_NoError) e = DNSServiceSetDispatchQueue(a->ref, ishx_dnssd_queue());
    if (e != kDNSServiceErr_NoError) {
        snprintf(err, err_len, "%s (%d)", dnssd_error_text(e), (int)e);
        if (a->ref) DNSServiceRefDeallocate(a->ref);
        free(a);
        return NULL;
    }
    // The first answer says whether iOS took it. Without one in 8 s (a Local
    // Network prompt still open), keep it: it registers once allowed.
    if (dispatch_semaphore_wait(a->done, dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC)) == 0
        && a->error != kDNSServiceErr_NoError) {
        snprintf(err, err_len, "%s (%d)", dnssd_error_text(a->error), (int)a->error);
        DNSServiceRef ref = a->ref;
        dispatch_sync(ishx_dnssd_queue(), ^{ DNSServiceRefDeallocate(ref); });
        free(a);
        return NULL;
    }
    return a;
}

static void ishx_wasm_withdraw(void *ctx, void *handle) {
    (void)ctx;
    ishx_advert *a = handle;
    if (!a) return;
    DNSServiceRef ref = a->ref;
    // Deallocate on the queue the callbacks run on, so none is in flight.
    dispatch_sync(ishx_dnssd_queue(), ^{ DNSServiceRefDeallocate(ref); });
    free(a);
}

static void ishx_wasm_notify(void *ctx, const char *title, const char *body) {
    (void)ctx;
    UNMutableNotificationContent *content = [[UNMutableNotificationContent alloc] init];
    content.title = @(title ?: "");
    content.body = @(body ?: "");
    content.sound = [UNNotificationSound defaultSound];
    UNNotificationRequest *req = [UNNotificationRequest
        requestWithIdentifier:[NSString stringWithFormat:@"ishx-wasm-%@", NSUUID.UUID.UUIDString]
                      content:content
                      trigger:nil];
    UNUserNotificationCenter *center = [UNUserNotificationCenter currentNotificationCenter];
    [center requestAuthorizationWithOptions:(UNAuthorizationOptionAlert | UNAuthorizationOptionSound)
                          completionHandler:^(BOOL granted, NSError *error) {
        (void)error;
        if (granted) [center addNotificationRequest:req withCompletionHandler:nil];
    }];
}

static void ishx_wasm_copy(void *ctx, const char *text, size_t len) {
    (void)ctx;
    NSString *s = [[NSString alloc] initWithBytes:text length:len encoding:NSUTF8StringEncoding];
    if (!s) return;
    dispatch_async(dispatch_get_main_queue(), ^{ [UIPasteboard generalPasteboard].string = s; });
}

// Abort: `kill`/Ctrl-C on the guest task. The callback can't tell runs apart,
// so it stops every program running; a second program in another tab is rare.
static _Atomic int ishx_wasm_running;
static volatile int ishx_wasm_abort;

static bool ishx_wasm_abort_handler(int sig) {
    (void)sig;
    if (atomic_load(&ishx_wasm_running) == 0) return false;
    ishx_wasm_abort = 1;
    return true;
}

static NSData *ishx_read_program(const char *arg0, bool *bundled, NSString **why) {
    *bundled = false;
    NSFileManager *fm = NSFileManager.defaultManager;
    NSMutableArray<NSString *> *candidates = [NSMutableArray array];
    NSString *a0 = @(arg0);
    if ([a0 containsString:@"/"]) {
        // Absolute guest paths arrive translated to host paths; relative
        // ones resolve against the working directory the kernel set.
        [candidates addObject:a0];
    } else {
        // Found on $PATH by the shell: look in the usual places.
        for (NSString *dir in @[ @"/usr/local/sbin", @"/usr/local/bin", @"/usr/sbin", @"/usr/bin", @"/sbin", @"/bin" ]) {
            NSString *host = noff_resolve_host_path([dir stringByAppendingPathComponent:a0]);
            if (host) [candidates addObject:host];
        }
        [candidates addObject:a0];
    }
    for (NSString *path in candidates) {
        NSData *d = [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:nil];
        if (d) {
            if (rsw_is_wasm(d.bytes, d.length)) return d;
            *why = [NSString stringWithFormat:@"%@ is not a WASM program (%lu bytes; a download that failed?)",
                    a0, (unsigned long)d.length];
            break;
        }
    }
    // siboot-pair.wasm left FrizzleM/siboot on 2026-11-26 (siboot 0.22.0), so
    // its old download URL answers 404. iSHX carries a copy (MIT, 0.4.0): the
    // rootshell steps work as written even when the download failed.
    if ([a0.lastPathComponent isEqualToString:@"siboot-pair.wasm"]) {
        NSString *path = [NSBundle.mainBundle pathForResource:@"siboot-pair" ofType:@"wasm"];
        NSData *d = path ? [NSData dataWithContentsOfFile:path] : nil;
        if (d && rsw_is_wasm(d.bytes, d.length)) {
            *bundled = true;
            return d;
        }
    }
    if (!*why) *why = [NSString stringWithFormat:@"%@: no such file", a0];
    (void)fm;
    return nil;
}

static int wasm_handler(int argc, char **argv, int in_fd, int out_fd, int err_fd) {
    @autoreleasepool {
        if (argc < 1 || !argv[0]) return 127;
        bool bundled = false;
        NSString *why = nil;
        NSData *program = ishx_read_program(argv[0], &bundled, &why);
        if (!program) {
            dprintf(err_fd, "%s\n", why.UTF8String);
            return 127;
        }
        bool sibootPair = [@(argv[0]).lastPathComponent isEqualToString:@"siboot-pair.wasm"];
        if (sibootPair) {
            dprintf(out_fd,
                    "\033[1;36miSHX\033[0m runs siboot-pair as rootshell would%s.\n"
                    "Its notes about rootshell apply to iSHX: keep iSHX open; it\n"
                    "keeps itself running while you are in Settings.\n\n",
                    bundled ? " (its own copy: the download is gone)" : "");
        }

        int root = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (root < 0) {
            dprintf(err_fd, "iSHX: can't open the working directory: %s\n", strerror(errno));
            return 126;
        }

        // argv[0] as the user typed it, as rootshell passes it.
        NSMutableArray<NSString *> *args = [NSMutableArray array];
        for (int i = 0; i < argc; i++) [args addObject:@(argv[i])];
        const char **cargv = calloc((size_t)argc + 1, sizeof(char *));
        for (int i = 0; i < argc; i++) cargv[i] = args[(NSUInteger)i].UTF8String;

        static const char *const env[] = {
            "HOME=/", "PWD=/", "USER=mobile", "TERM=xterm-256color", "LANG=en_US.UTF-8",
            "ISHX=1",
        };
        NSString *stop = [NSString stringWithFormat:
            @"\n\033[1;32m✓\033[0m iSHX: the pairing file is saved here as rp_pairing_file.plist.\n"
             "  siboot runs in this same app, so there is nothing to hand off.\n"
             "  Install iLoader X with it (connect LocalDevVPN first):\n\n"
             "  wget -qO- https://raw.githubusercontent.com/FrizzleM/siboot/main/minis/install.sh"
             " | sh -s -- --pairing-file \"$PWD/rp_pairing_file.plist\" --ipa %@\n\n",
            ISHX_ILOADERX_IPA];

        rsw_host host = {
            .ctx = NULL,
            .advertise = ishx_wasm_advertise,
            .withdraw = ishx_wasm_withdraw,
            .notify = ishx_wasm_notify,
            .copy = ishx_wasm_copy,
        };
        rsw_options o = {
            .wasm = program.bytes,
            .wasm_len = program.length,
            .argc = argc,
            .argv = cargv,
            .envc = (int)(sizeof(env) / sizeof(env[0])),
            .envp = env,
            .root_dirfd = root,
            .in_fd = in_fd,
            .out_fd = out_fd,
            .err_fd = err_fd,
            .host = &host,
            .abort_flag = &ishx_wasm_abort,
            .stop_on_listen_port = sibootPair ? 61207 : 0,
            .stop_message = sibootPair ? stop.UTF8String : NULL,
        };

        if (atomic_fetch_add(&ishx_wasm_running, 1) == 0) ishx_wasm_abort = 0;
        [ISHXKeepAlive begin];
        char err[512] = "";
        int rc = rsw_run(&o, err, sizeof(err));
        [ISHXKeepAlive end];
        atomic_fetch_sub(&ishx_wasm_running, 1);

        free(cargv);
        close(root);
        if (rc < 0) {
            dprintf(err_fd, "%s: %s\n", argv[0], err[0] ? err : "failed");
            return 1;
        }
        return rc;
    }
}

// ============================================================================
// Registration
// ============================================================================

void ishx_offloads_register(void) {
    // `hostname` / `uname -n` in the shell say what the prompt says.
    uname_hostname_override = "ishx";

    if (native_offload_add_handler("minis-bonjour", bonjour_handler) == 0) {
        noff_ensure_guest_stub("/usr/local/bin/minis-bonjour");
    } else {
        NSLog(@"iSHX: minis-bonjour not registered (offload table full)");
    }
    if (native_offload_add_handler("ifconfig", ifconfig_handler) == 0) {
        noff_ensure_guest_stub("/usr/local/bin/ifconfig");
    } else {
        NSLog(@"iSHX: ifconfig not registered (offload table full)");
    }
    // The kernel matches any program name ending in .wasm against "*.wasm"
    // (deps/patches/ish/0001-ishx-offloads.patch).
    if (native_offload_add_handler("*.wasm", wasm_handler) == 0) {
        native_offload_set_abort_handler("*.wasm", ishx_wasm_abort_handler);
    } else {
        NSLog(@"iSHX: *.wasm not registered (offload table full)");
    }
}
