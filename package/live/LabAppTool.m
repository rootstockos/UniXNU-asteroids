// SPDX-License-Identifier: BSD-2-Clause-Patent
// unixnu-labapp: puts the test app that a lab image carries (package/live/LabCard) among iOS's apps, and takes it away again.
//   install     containers from containermanagerd, a copy of the app, and the one record installd describes it with to LaunchServices
//   remove      takes back exactly that; also after a run that stopped halfway
//   status      what is there; changes nothing
// It installs no other app, and it does not ask installd to install: installd wants a signer, and that check stays as it is. The steps and
// their order are in LabAppCore.h.
#import "LabAppCore.h"
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/wait.h>

int proc_listallpids(void *buffer, int size);   // libproc.h is not in the iOS SDK
int proc_pidpath(int pid, void *buffer, uint32_t size);
extern char **environ;

@interface LSApplicationRecord : NSObject
+ (NSEnumerator *)enumeratorWithOptions:(NSUInteger)options;
- (instancetype)initWithBundleIdentifier:(NSString *)name allowPlaceholder:(BOOL)allow error:(NSError **)error;
@property (readonly) NSString *bundleIdentifier;
@property (readonly) NSURL *URL;
@end
@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)registerContainerizedApplicationWithInfoDictionaries:(NSArray *)records operationUUID:(NSUUID *)operation requestContext:(id)context
    saveObserver:(id)observer registrationError:(NSError **)error;
- (BOOL)unregisterContainerizedApplicationWithBundleIdentifier:(NSString *)name operationUUID:(NSUUID *)operation unregistrationOperation:(NSUInteger)what
    requestContext:(id)context saveObserver:(id)observer unregistrationError:(NSError **)error;
@end
@interface MCMContainer : NSObject
+ (instancetype)containerWithIdentifier:(NSString *)name createIfNecessary:(BOOL)create existed:(BOOL *)existed error:(NSError **)error;
- (void)destroyContainerWithCompletion:(void (^)(void))done;
@property (readonly) NSURL *url;
@end
#define UNREGISTER_APP 3   // the app and its placeholder: what installd passes when an app is deleted
#define LS_NOT_FOUND (-10814)

// `unixnu-labapp apps`: a property list for the parent. A process of its own each time, because LaunchServices keeps the database it once
// opened: the program that registers an app may go on seeing the list from before.
static int list_apps(void) {
    Class record = NSClassFromString(@"LSApplicationRecord");
    NSMutableDictionary *apps = [NSMutableDictionary dictionary];
    for (LSApplicationRecord *app in [record enumeratorWithOptions:0])
        if (app.bundleIdentifier) apps[app.bundleIdentifier] = app.URL.path ?: @"";
    NSError *error = nil;
    LSApplicationRecord *ours = [[record alloc] initWithBundleIdentifier:LAB_APP_ID allowPlaceholder:YES error:&error];
    if (ours) apps[LAB_APP_ID] = ours.URL.path ?: @"";
    else if (error.code != LS_NOT_FOUND) { lab_say(@"LaunchServices: %@", error); return 1; }
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:apps format:NSPropertyListBinaryFormat_v1_0 options:0 error:NULL];
    return data && fwrite(data.bytes, 1, data.length, stdout) == data.length && !fflush(stdout) ? 0 : 1;
}

@interface Phone : NSObject <LabSystem>
@end
@implementation Phone
- (NSDictionary *)apps {
    char program[PATH_MAX];
    uint32_t size = sizeof program;
    int ends[2], status = -1;
    if (_NSGetExecutablePath(program, &size) || pipe(ends)) return nil;
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, ends[1], 1);
    posix_spawn_file_actions_addclose(&actions, ends[0]);
    posix_spawn_file_actions_addclose(&actions, ends[1]);
    char *arguments[] = {"unixnu-labapp", "apps", NULL};
    pid_t child;
    int error = posix_spawn(&child, program, &actions, NULL, arguments, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(ends[1]);
    NSData *data = error ? nil : [[[NSFileHandle alloc] initWithFileDescriptor:ends[0] closeOnDealloc:NO] readDataToEndOfFile];
    close(ends[0]);
    if (error) return nil;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (status) { lab_say(@"listing the apps failed (0x%x)", status); return nil; }
    id apps = [NSPropertyListSerialization propertyListWithData:data options:0 format:NULL error:NULL];
    return [apps isKindOfClass:NSDictionary.class] ? apps : nil;
}
static MCMContainer *container(LabPart part, BOOL create, BOOL *existed, NSError **error) {
    Class kind = NSClassFromString(part == LabBundle ? @"MCMAppContainer" : @"MCMAppDataContainer");
    return [kind containerWithIdentifier:LAB_APP_ID createIfNecessary:create existed:existed error:error];
}
- (NSString *)container:(LabPart)part create:(BOOL)create existed:(BOOL *)existed {
    BOOL was = NO;
    NSError *error = nil;
    NSString *path = container(part, create, &was, &error).url.path;
    if (!path && create) lab_say(@"containermanagerd: %@", error);
    if (existed) *existed = was;
    return path;
}
- (BOOL)deleteContainer:(LabPart)part {
    MCMContainer *it = container(part, NO, NULL, NULL);
    if (!it) return YES;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [it destroyContainerWithCompletion:^{ dispatch_semaphore_signal(done); }];   // whether it worked, the caller sees for itself
    return !dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC));
}
- (NSArray *)describe {
    NSArray *(*describe)(NSString *, NSDictionary *, NSError **) = (typeof(describe))dlsym(RTLD_DEFAULT, "MobileInstallationCopyContainerizedAppInfoForLaunchServices");
    NSError *error = nil;
    NSArray *records = describe ? describe(LAB_APP_ID, nil, &error) : nil;
    if (!records) lab_say(@"installd: %@", error ?: @"no such call");
    return [records isKindOfClass:NSArray.class] ? records : nil;
}
- (BOOL)registerApp:(NSDictionary *)record {
    NSError *error = nil;
    if ([[NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace] registerContainerizedApplicationWithInfoDictionaries:@[record]
            operationUUID:NSUUID.UUID requestContext:nil saveObserver:nil registrationError:&error]) return YES;
    lab_say(@"LaunchServices refuses the app: %@", error);
    return NO;
}
- (BOOL)unregisterApp {
    NSError *error = nil;
    if ([[NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace] unregisterContainerizedApplicationWithBundleIdentifier:LAB_APP_ID
            operationUUID:NSUUID.UUID unregistrationOperation:UNREGISTER_APP requestContext:nil saveObserver:nil unregistrationError:&error]) return YES;
    lab_say(@"LaunchServices does not let the app go: %@", error);
    return NO;
}
- (BOOL)stopProgramsBelow:(NSString *)folder {
    for (int round = 0; round < 30; ++round) {
        int pids[4096], n = proc_listallpids(pids, sizeof pids), found = 0;
        if (n <= 0) return NO;
        for (int i = 0; i < n && i < 4096; ++i) {
            char path[4096];
            int length = pids[i] > 1 ? proc_pidpath(pids[i], path, sizeof path) : 0;
            if (length <= 0 || !lab_below([[NSString alloc] initWithBytes:path length:length encoding:NSUTF8StringEncoding], folder)) continue;
            ++found;
            kill(pids[i], SIGKILL);
        }
        if (!found) return YES;
        usleep(100000);
    }
    return NO;
}
- (BOOL)flush:(int)file { return !fcntl(file, F_FULLFSYNC) || !fsync(file); }
@end

int main(int argc, char **argv) { @autoreleasepool {
    const char *verb = argc == 2 ? argv[1] : "";
    dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
    if (!strcmp(verb, "apps")) return list_apps();
    const BOOL install = !strcmp(verb, "install"), take = !strcmp(verb, "remove"), status = !strcmp(verb, "status");
    if (!install && !take && !status) { fprintf(stderr, "usage: unixnu-labapp install | remove | status\n"); return 64; }
    if (geteuid()) { fprintf(stderr, "only for root\n"); return 77; }
    static const char *const needed[] = {"MobileContainerManager", "MobileInstallation"};
    for (size_t i = 0; i < sizeof needed / sizeof *needed; ++i) {
        char path[256];
        snprintf(path, sizeof path, "/System/Library/PrivateFrameworks/%s.framework/%s", needed[i], needed[i]);
        if (!dlopen(path, RTLD_NOW)) { fprintf(stderr, "%s\n", dlerror()); return LAB_FAILED; }
    }
    LabPlaces *places = [LabPlaces new];
    places.source = @"/private/var/ngpu/wifi-bin/unixnu-labcard/" LAB_APP_FOLDER;
    places.state = @"/private/var/db/unixnu/labapp";
    places.bundles = @"/private/var/containers/Bundle/Application";
    places.data = @"/private/var/mobile/Containers/Data/Application";
    places.owner = places.group = 33;   // _installd
    LabInstaller *installer = [[LabInstaller alloc] initWithSystem:[Phone new] places:places];
    if (status) return [installer status];

    signal(SIGHUP, SIG_IGN);   // the connection may go; the steps go on
    signal(SIGPIPE, SIG_IGN);
    mkdir("/private/var/db/unixnu", 0755);
    mkdir(places.state.fileSystemRepresentation, 0700);
    int lock = open([places.state stringByAppendingPathComponent:@"lock"].fileSystemRepresentation, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0) { perror("lock"); return LAB_FAILED; }
    if (flock(lock, LOCK_EX | LOCK_NB)) { fprintf(stderr, "another run is not finished yet\n"); return LAB_REFUSED; }
    alarm(180);   // a service that never answers: the journal says how far it came, and remove goes on from there
    return install ? [installer install] : [installer remove];
}}
