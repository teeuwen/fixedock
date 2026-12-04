#include <ApplicationServices/ApplicationServices.h>
#include <copyfile.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LABEL "local.fixedock"
#ifndef LAUNCHCTL
#define LAUNCHCTL "/bin/launchctl"
#endif

extern char **environ;

#define MAX_DISPLAYS 16
#define ZONE 10             /* height of the blocked strip on other displays */
#define MARKER 0xF17ED0C    /* tags our own synthetic mouse events */

#define APPROACH_STEPS 8    /* pointer moves towards the edge ... */
#define HOLD_STEPS 25       /* ... then keeps pushing against it */
#define STEP_SECONDS 0.02

typedef struct {
    CGDirectDisplayID id;
    CGRect frame;
} Display;

typedef struct {
    Display items[MAX_DISPLAYS];
    int count;
    CGDirectDisplayID primary;
    bool bottom;            /* is the Dock at the bottom? */
} Layout;

static Layout layout;
static CFMachPortRef tap;

static struct {
    CFRunLoopTimerRef timer;    /* non-NULL while the Dock is being moved */
    int step;
    double x, edge;
    CGPoint original;
} move;

static struct {
    double at[2];               /* times at which to check where the Dock is */
    int count, next;
} pending;

static void say(const char *format, ...)
{
    char stamp[32];
    time_t now = time(NULL);
    strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", localtime(&now));
    printf("%s ", stamp);
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    putchar('\n');
    fflush(stdout);
}

static void die(const char *what)
{
    fprintf(stderr, "fixedock: %s\n", what);
    exit(1);
}

/* Runs a command and returns its exit status, or -1. */
static int execute(char *const argv[], bool quiet)
{
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    if (quiet) {
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }
    pid_t pid;
    int status = -1;
    if (posix_spawn(&pid, argv[0], &actions, NULL, argv, environ) == 0 &&
        waitpid(pid, &status, 0) == pid)
        status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    posix_spawn_file_actions_destroy(&actions);
    return status;
}

/* --- queries ------------------------------------------------------------- */

static bool dock_at_bottom(void)
{
    CFStringRef app = CFSTR("com.apple.dock");
    CFPreferencesAppSynchronize(app);
    CFPropertyListRef value = CFPreferencesCopyAppValue(CFSTR("orientation"), app);
    bool bottom = !value || CFEqual(value, CFSTR("bottom"));
    if (value)
        CFRelease(value);
    return bottom;
}

static Layout read_layout(void)
{
    Layout result = {0};
    CGDirectDisplayID ids[MAX_DISPLAYS];
    uint32_t count = 0;
    if (CGGetActiveDisplayList(MAX_DISPLAYS, ids, &count) != kCGErrorSuccess)
        count = 0;
    for (uint32_t i = 0; i < count; i++)
        result.items[i] = (Display){ids[i], CGDisplayBounds(ids[i])};
    result.count = (int)count;
    result.primary = CGMainDisplayID();
    result.bottom = dock_at_bottom();
    return result;
}

static bool same_layout(const Layout *a, const Layout *b)
{
    if (a->count != b->count || a->primary != b->primary || a->bottom != b->bottom)
        return false;
    for (int i = 0; i < a->count; i++)
        if (a->items[i].id != b->items[i].id ||
            !CGRectEqualToRect(a->items[i].frame, b->items[i].frame))
            return false;
    return true;
}

static bool screen_locked(void)
{
    CFDictionaryRef session = CGSessionCopyCurrentDictionary();
    if (!session)
        return true;    /* no GUI session available */
    CFBooleanRef value = CFDictionaryGetValue(session, CFSTR("CGSSessionScreenIsLocked"));
    bool locked = value && CFBooleanGetValue(value);
    CFRelease(session);
    return locked;
}

static pid_t dock_pid(void)
{
    pid_t pids[8192];
    int count = proc_listallpids(pids, sizeof pids);
    for (int i = 0; i < count; i++) {
        struct proc_bsdinfo info;
        if (proc_pidinfo(pids[i], PROC_PIDTBSDINFO, 0, &info, sizeof info) == sizeof info &&
            info.pbi_uid == getuid() && strcmp(info.pbi_comm, "Dock") == 0)
            return pids[i];
    }
    return 0;
}

static CFTypeRef ax_copy(AXUIElementRef element, CFStringRef attribute)
{
    CFTypeRef value = NULL;
    if (AXUIElementCopyAttributeValue(element, attribute, &value) != kAXErrorSuccess)
        return NULL;
    return value;
}

static bool ax_frame(AXUIElementRef element, CGRect *frame)
{
    CFTypeRef position = ax_copy(element, kAXPositionAttribute);
    CFTypeRef size = ax_copy(element, kAXSizeAttribute);
    bool ok = position && size &&
        AXValueGetValue(position, kAXValueTypeCGPoint, &frame->origin) &&
        AXValueGetValue(size, kAXValueTypeCGSize, &frame->size);
    if (position)
        CFRelease(position);
    if (size)
        CFRelease(size);
    return ok;
}

/* Frame of the Dock's icon list. Needs Accessibility permission. */
static bool dock_frame(CGRect *frame)
{
    pid_t pid = dock_pid();
    if (!pid)
        return false;
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    AXUIElementSetMessagingTimeout(app, 0.5);   /* we block the mouse while waiting */
    CFArrayRef children = ax_copy(app, kAXChildrenAttribute);
    bool found = false;
    for (CFIndex i = 0; children && !found && i < CFArrayGetCount(children); i++) {
        AXUIElementRef child = CFArrayGetValueAtIndex(children, i);
        CFTypeRef role = ax_copy(child, kAXRoleAttribute);
        if (role && CFEqual(role, kAXListRole))
            found = ax_frame(child, frame);
        if (role)
            CFRelease(role);
    }
    if (children)
        CFRelease(children);
    CFRelease(app);
    return found;
}

/* --- geometry ------------------------------------------------------------ */

static bool covered(const Layout *l, double x, double y)
{
    for (int i = 0; i < l->count; i++)
        if (CGRectContainsPoint(l->items[i].frame, CGPointMake(x, y)))
            return true;
    return false;
}

/* The non-primary display whose Dock trigger strip contains p, or NULL. */
static const Display *blocked_display(const Layout *l, CGPoint p)
{
    for (int i = 0; i < l->count; i++) {
        const Display *d = &l->items[i];
        double bottom = CGRectGetMaxY(d->frame);
        if (d->id == l->primary || !CGRectContainsPoint(d->frame, p) || p.y < bottom - ZONE)
            continue;
        /* With another display right below, this is a passage, not an edge. */
        if (!covered(l, p.x, bottom + 1))
            return d;
    }
    return NULL;
}

/* Which display a bottom Dock belongs to. A hidden Dock sits just below it. */
static CGDirectDisplayID display_of_dock(const Layout *l, CGRect dock)
{
    double center = CGRectGetMidX(dock), best = 0;
    CGDirectDisplayID result = kCGNullDirectDisplay;
    for (int i = 0; i < l->count; i++) {
        CGRect f = l->items[i].frame;
        if (center < CGRectGetMinX(f) || center >= CGRectGetMaxX(f))
            continue;
        double shown = fabs(CGRectGetMaxY(dock) - CGRectGetMaxY(f));
        double hidden = fabs(CGRectGetMinY(dock) - CGRectGetMaxY(f));
        double distance = fmin(shown, hidden);
        if (result == kCGNullDirectDisplay || distance < best) {
            result = l->items[i].id;
            best = distance;
        }
    }
    return result;
}

/* An x coordinate where the bottom of d is a real screen edge. */
static bool free_edge_x(const Layout *l, const Display *d, double *x)
{
    static const double fractions[] = {0.5, 0.25, 0.75, 0.05, 0.95};
    for (int i = 0; i < 5; i++) {
        *x = CGRectGetMinX(d->frame) + CGRectGetWidth(d->frame) * fractions[i];
        if (!covered(l, *x, CGRectGetMaxY(d->frame) + 1))
            return true;
    }
    return false;
}

/* --- moving the Dock ------------------------------------------------------ */

static void push_pointer(double x, double y)
{
    CGPoint point = CGPointMake(x, y);
    CGWarpMouseCursorPosition(point);
    CGEventRef event = CGEventCreateMouseEvent(NULL, kCGEventMouseMoved, point, kCGMouseButtonLeft);
    if (!event)
        return;
    CGEventSetIntegerValueField(event, kCGEventSourceUserData, MARKER);
    CGEventSetIntegerValueField(event, kCGMouseEventDeltaY, 7);
    CGEventPost(kCGHIDEventTap, event);
    CFRelease(event);
}

static void move_step(CFRunLoopTimerRef timer, void *info)
{
    if (move.step < APPROACH_STEPS) {
        double remaining = APPROACH_STEPS - 1 - move.step;
        push_pointer(move.x, move.edge - 49 * remaining / (APPROACH_STEPS - 1));
    } else if (move.step < APPROACH_STEPS + HOLD_STEPS) {
        push_pointer(move.x, move.edge);
    } else {
        CGWarpMouseCursorPosition(move.original);
        CGAssociateMouseAndMouseCursorPosition(true);
        CFRunLoopTimerInvalidate(timer);
        CFRelease(timer);
        move.timer = NULL;
    }
    move.step++;
}

static void add_timer(CFRunLoopTimerRef *timer, double interval, CFRunLoopTimerCallBack callback)
{
    *timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + interval, interval,
                                  0, 0, callback, NULL);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), *timer, kCFRunLoopCommonModes);
}

static void move_dock_to_primary(void)
{
    if (move.timer || !layout.bottom || layout.count < 2)
        return;
    const Display *primary = NULL;
    for (int i = 0; i < layout.count; i++)
        if (layout.items[i].id == layout.primary)
            primary = &layout.items[i];
    if (!primary)
        return;
    CGRect dock;
    CGDirectDisplayID current =
        dock_frame(&dock) ? display_of_dock(&layout, dock) : kCGNullDirectDisplay;
    if (current == layout.primary)
        return;
    if (current == kCGNullDirectDisplay)    /* e.g. an OS upgrade changed the Dock */
        say("warning: cannot tell which display the Dock is on, assuming it needs moving");
    if (!free_edge_x(&layout, primary, &move.x)) {
        say("cannot move the Dock: the primary display has no free bottom edge");
        return;
    }
    CGEventRef here = CGEventCreate(NULL);
    if (!here)
        return;
    move.original = CGEventGetLocation(here);
    CFRelease(here);
    move.edge = CGRectGetMaxY(primary->frame) - 1;
    move.step = 0;
    say("moving the Dock to the primary display");
    add_timer(&move.timer, STEP_SECONDS, move_step);
}

/* --- daemon -------------------------------------------------------------- */

static CGEventRef on_event(CGEventTapProxy proxy, CGEventType type, CGEventRef event, void *info)
{
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        CGEventTapEnable(tap, true);
        return event;
    }
    if (type != kCGEventMouseMoved)
        return event;
    if (move.timer)     /* only our own events count while moving the Dock */
        return CGEventGetIntegerValueField(event, kCGEventSourceUserData) == MARKER ? event : NULL;
    if (!layout.bottom)
        return event;
    return blocked_display(&layout, CGEventGetLocation(event)) ? NULL : event;
}

static void schedule(const char *reason, double first, double second)
{
    double now = CFAbsoluteTimeGetCurrent();
    say("%s: will check the Dock location", reason);
    pending.at[0] = now + first;
    pending.at[1] = now + second;
    pending.count = 2;
    pending.next = 0;
}

static void on_display_change(CGDirectDisplayID id, CGDisplayChangeSummaryFlags flags, void *info)
{
    if (flags & kCGDisplayBeginConfigurationFlag)
        return;
    layout = read_layout();
    schedule("display change", 2, 8);
}

/* Runs every second: notices wake, unlock and layout changes. */
static void on_tick(CFRunLoopTimerRef timer, void *info)
{
    static double last;
    static bool was_locked;
    if (!AXIsProcessTrusted()) {
        say("Accessibility permission revoked, exiting");
        exit(1);
    }
    double now = CFAbsoluteTimeGetCurrent();
    bool locked = screen_locked();
    Layout current = read_layout();
    bool changed = !same_layout(&layout, &current);
    layout = current;
    if (was_locked && !locked)
        schedule("unlock", 1, 6);
    else if (last && now - last > 10)
        schedule("wake", 3, 8);
    else if (changed)
        schedule("layout change", 2, 8);
    last = now;
    was_locked = locked;
    bool busy = locked || CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState,
                                                   kCGMouseButtonLeft);
    if (pending.next < pending.count && now >= pending.at[pending.next] && !busy) {
        pending.next++;
        move_dock_to_primary();
    }
}

static void executable_path(char *path)
{
    char raw[PATH_MAX];
    uint32_t size = sizeof raw;
    if (_NSGetExecutablePath(raw, &size) != 0 || !realpath(raw, path))
        die("cannot find my own executable");
}

/*
 * A process that started without the permission may only get it once restarted.
 * So ask fresh processes, and start over as soon as one of them has it.
 */
static void wait_for_permission(void)
{
    if (AXIsProcessTrusted())
        return;
    char path[PATH_MAX];
    executable_path(path);
    say("waiting for Accessibility permission for %s", path);
    const void *keys[] = {kAXTrustedCheckOptionPrompt};
    const void *values[] = {kCFBooleanTrue};
    CFDictionaryRef options = CFDictionaryCreate(NULL, keys, values, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    AXIsProcessTrustedWithOptions(options);
    CFRelease(options);
    char *check[] = {path, "trusted", NULL};
    do
        sleep(2);
    while (execute(check, true) != 0);
    say("permission granted, restarting");
    char *again[] = {path, "run", NULL};
    execv(path, again);
    die("could not restart");
}

static int run(void)
{
    wait_for_permission();
    layout = read_layout();
    tap = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
                           CGEventMaskBit(kCGEventMouseMoved), on_event, NULL);
    if (!tap)
        die("could not create the event tap; check Accessibility permission");
    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(NULL, tap, 0);
    CFRunLoopAddSource(CFRunLoopGetCurrent(), source, kCFRunLoopCommonModes);
    CFRelease(source);      /* the run loop keeps its own reference */
    CGDisplayRegisterReconfigurationCallback(on_display_change, NULL);
    CGEventTapEnable(tap, true);
    schedule("startup", 2, 8);
    CFRunLoopTimerRef ticker;
    add_timer(&ticker, 1.0, on_tick);
    say("running, %d display(s)", layout.count);
    CFRunLoopRun();
    return 0;
}

/* --- LaunchAgent ---------------------------------------------------------- */

typedef struct {
    char dir[PATH_MAX], binary[PATH_MAX], agents[PATH_MAX], plist[PATH_MAX], log[PATH_MAX];
} Paths;

static Paths paths(void)
{
    const char *home = getenv("HOME");
    if (!home || strlen(home) > PATH_MAX - 128)
        die("HOME is not usable");
    Paths p;
    snprintf(p.dir, PATH_MAX, "%s/Library/Application Support/fixedock", home);
    snprintf(p.binary, PATH_MAX, "%s/Library/Application Support/fixedock/fixedock", home);
    snprintf(p.agents, PATH_MAX, "%s/Library/LaunchAgents", home);
    snprintf(p.plist, PATH_MAX, "%s/Library/LaunchAgents/" LABEL ".plist", home);
    snprintf(p.log, PATH_MAX, "%s/Library/Logs/fixedock.log", home);
    return p;
}

static int launchctl(const char *verb, const char *first, const char *second, bool quiet)
{
    char *argv[] = {LAUNCHCTL, (char *)verb, (char *)first, (char *)second, NULL};
    return execute(argv, quiet);
}

static void service_name(char *name, size_t size)
{
    snprintf(name, size, "gui/%u/" LABEL, getuid());
}

static void unload(void)
{
    char service[64];
    service_name(service, sizeof service);
    launchctl("bootout", service, NULL, true);
    for (int i = 0; i < 50; i++) {      /* bootout finishes asynchronously */
        if (launchctl("print", service, NULL, true) != 0)
            return;
        usleep(100000);
    }
    die("the LaunchAgent is still loaded");
}

/* As root there is no desktop session to load into, and files end up root-owned. */
static void refuse_root(void)
{
    if (getuid() == 0)
        die("run this without sudo");
}

static void make_dir(const char *path)
{
    if (mkdir(path, 0755) != 0 && errno != EEXIST) {
        perror(path);
        exit(1);
    }
}

static CFStringRef string(const char *text)
{
    return CFStringCreateWithCString(NULL, text, kCFStringEncodingUTF8);
}

static void write_plist(const Paths *p)
{
    CFStringRef binary = string(p->binary), log = string(p->log);
    const void *arguments[] = {binary, CFSTR("run")};
    CFArrayRef argv = CFArrayCreate(NULL, arguments, 2, &kCFTypeArrayCallBacks);
    const void *keys[] = {
        CFSTR("Label"), CFSTR("ProgramArguments"), CFSTR("RunAtLoad"), CFSTR("KeepAlive"),
        CFSTR("LimitLoadToSessionType"), CFSTR("ProcessType"),
        CFSTR("StandardOutPath"), CFSTR("StandardErrorPath"),
    };
    const void *values[] = {
        CFSTR(LABEL), argv, kCFBooleanTrue, kCFBooleanTrue,
        CFSTR("Aqua"), CFSTR("Interactive"),    /* no throttling: we sit in the mouse path */
        log, log,
    };
    CFDictionaryRef dict = CFDictionaryCreate(NULL, keys, values, 8,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDataRef data = CFPropertyListCreateData(NULL, dict, kCFPropertyListXMLFormat_v1_0, 0, NULL);
    if (!data)
        die("could not create the LaunchAgent plist");
    FILE *file = fopen(p->plist, "wb");
    if (!file || fwrite(CFDataGetBytePtr(data), 1, CFDataGetLength(data), file) !=
                     (size_t)CFDataGetLength(data) || fclose(file) != 0) {
        fprintf(stderr, "fixedock: cannot write %s: %s\n", p->plist, strerror(errno));
        fprintf(stderr, "Check who owns it: ls -ldeO \"%s\" \"%s\"\n", p->agents, p->plist);
        exit(1);
    }
    CFRelease(data);
    CFRelease(dict);
    CFRelease(argv);
    CFRelease(binary);
    CFRelease(log);
}

static int install(void)
{
    refuse_root();
    Paths p = paths();
    char self[PATH_MAX], parent[PATH_MAX], domain[32];
    executable_path(self);
    const char *home = getenv("HOME");
    snprintf(parent, sizeof parent, "%s/Library", home);
    make_dir(parent);
    snprintf(parent, sizeof parent, "%s/Library/Application Support", home);
    make_dir(parent);
    snprintf(parent, sizeof parent, "%s/Library/Logs", home);
    make_dir(parent);
    make_dir(p.dir);
    make_dir(p.agents);
    unload();
    char installed[PATH_MAX];
    if (!realpath(p.binary, installed) || strcmp(self, installed) != 0) {
        /* Replace the file rather than overwrite it, or its signature breaks. */
        unlink(p.binary);
        if (copyfile(self, p.binary, NULL, COPYFILE_ALL) != 0) {
            perror(p.binary);
            return 1;
        }
    }
    write_plist(&p);
    snprintf(domain, sizeof domain, "gui/%u", getuid());
    if (launchctl("bootstrap", domain, p.plist, false) != 0)
        die("launchctl bootstrap failed");
    printf("Installed and started. Log: %s\n", p.log);
    printf("Allow fixedock under System Settings > Privacy & Security > Accessibility:\n  %s\n",
           p.binary);
    return 0;
}

static int uninstall(void)
{
    refuse_root();
    Paths p = paths();
    unload();
    unlink(p.plist);
    unlink(p.binary);
    rmdir(p.dir);
    printf("Uninstalled. You can also remove fixedock from the Accessibility list.\n");
    return 0;
}

static int status(void)
{
    layout = read_layout();
    for (int i = 0; i < layout.count; i++) {
        CGRect f = layout.items[i].frame;
        printf("display %u: %.0fx%.0f at (%.0f, %.0f)%s\n", layout.items[i].id,
               f.size.width, f.size.height, f.origin.x, f.origin.y,
               layout.items[i].id == layout.primary ? " (primary)" : "");
    }
    printf("Dock at bottom: %s\n", layout.bottom ? "yes" : "no");
    CGRect dock;
    if (!AXIsProcessTrusted())
        printf("Dock is on display: unknown (this shell lacks Accessibility permission)\n");
    else if (dock_frame(&dock))
        printf("Dock is on display: %u\n", display_of_dock(&layout, dock));
    else
        printf("Dock is on display: unknown\n");
    char service[64];
    service_name(service, sizeof service);
    printf("LaunchAgent: %s\n",
           launchctl("print", service, NULL, true) == 0 ? "loaded" : "not loaded");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2) {
        if (strcmp(argv[1], "run") == 0)
            return run();
        if (strcmp(argv[1], "install") == 0)
            return install();
        if (strcmp(argv[1], "uninstall") == 0)
            return uninstall();
        if (strcmp(argv[1], "status") == 0)
            return status();
        if (strcmp(argv[1], "trusted") == 0)     /* used by wait_for_permission */
            return AXIsProcessTrusted() ? 0 : 1;
    }
    fprintf(stderr, "usage: fixedock install | uninstall | status | run\n");
    return 2;
}
