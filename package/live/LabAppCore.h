// SPDX-License-Identifier: BSD-2-Clause-Patent
// The lab installer's steps: put our one test app on the phone and take exactly that away again. LabAppTool.m does the work with iOS's own
// services, tests/labapp_host.m with pretended ones.
//
// What it creates: one bundle container, one data container and one record in LaunchServices' database, all for LAB_APP_ID. Before each of
// them the journal says that it comes, afterwards what came of it; so a stop at any moment leaves enough for `remove` to finish. Nothing is
// deleted that the journal does not name.
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <unistd.h>

#define LAB_APP_ID @"org.unixnu.labcard"
#define LAB_APP_FOLDER @"LabCard.app"
#define LAB_APP_COPY @"LabCard.copying"   // no .app: installd does not take a half copy for an app
enum { LAB_OK = 0, LAB_REFUSED = 1, LAB_NOT_CARRIED = 2, LAB_OTHERS_CHANGED = 3, LAB_FAILED = 4 };
typedef NS_ENUM(int, LabPart) { LabBundle, LabData };

@protocol LabSystem
// The apps iOS knows, bundle id to folder; our own id also as a mere placeholder (""). nil: not readable.
- (NSDictionary<NSString *, NSString *> *)apps;
// The container for LAB_APP_ID, or nil. With create it is made if there is none, and *existed says whether there was one.
- (NSString *)container:(LabPart)part create:(BOOL)create existed:(BOOL *)existed;
- (BOOL)deleteContainer:(LabPart)part;
- (NSArray *)describe;                                   // installd's own description of the app in the containers, for LaunchServices
- (BOOL)registerApp:(NSDictionary *)record;              // this one record; nothing is rebuilt
- (BOOL)unregisterApp;
- (BOOL)stopProgramsBelow:(NSString *)folder;
- (BOOL)flush:(int)file;                                 // down to the storage chip
@end

@interface LabPlaces : NSObject
@property (copy) NSString *source, *state, *bundles, *data;   // the image's app; our journal's folder; where containers of either kind live
@property uid_t owner;                                        // of installed bundles
@property gid_t group;
@end
@implementation LabPlaces
@end

@interface LabInstaller : NSObject
- (instancetype)initWithSystem:(id<LabSystem>)system places:(LabPlaces *)places;
- (int)install;
- (int)remove;
- (int)status;
@end

static void lab_say(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);
static void lab_say(NSString *format, ...) {
    va_list list;
    va_start(list, format);
    fprintf(stderr, "%s\n", [[NSString alloc] initWithFormat:format arguments:list].UTF8String);
    va_end(list);
}
static NSString *lab_plain(NSString *path) {   // one spelling: /var is a link to /private/var
    path = path.stringByStandardizingPath;
    return [path hasPrefix:@"/private/"] ? [path substringFromIndex:8] : path;
}
static BOOL lab_same(NSString *a, NSString *b) { return a && b && [lab_plain(a) isEqualToString:lab_plain(b)]; }
static BOOL lab_below(NSString *path, NSString *folder) { return path && folder && [lab_plain(path) hasPrefix:[lab_plain(folder) stringByAppendingString:@"/"]]; }
static BOOL lab_there(NSString *path) { struct stat s; return !lstat(path.fileSystemRepresentation, &s); }

static uid_t lab_owner;
static gid_t lab_group;
static int lab_own(const char *path, const struct stat *s, int kind, struct FTW *at) {
    (void)at;
    if (kind != FTW_F && kind != FTW_DP) return -1;
    if (lchown(path, lab_owner, lab_group)) return -1;
    return chmod(path, kind == FTW_DP || (s->st_mode & 0100) ? 0755 : 0644);
}
static int lab_plain_files(const char *path, const struct stat *s, int kind, struct FTW *at) {
    (void)path; (void)s; (void)at;
    return kind == FTW_F || kind == FTW_D ? 0 : -1;
}

@implementation LabInstaller {
    id<LabSystem> _system;
    LabPlaces *_places;
    NSMutableDictionary *_journal;   // id, state (installing, installed, removing), bundle and data ("creating" or a path), registered
}
- (instancetype)initWithSystem:(id<LabSystem>)system places:(LabPlaces *)places {
    if ((self = [super init])) { _system = system; _places = places; }
    return self;
}

- (NSString *)file { return [_places.state stringByAppendingPathComponent:@"journal.plist"]; }
- (BOOL)flushPath:(NSString *)path {
    int file = open(path.fileSystemRepresentation, O_RDONLY | O_NOFOLLOW);
    if (file < 0) return NO;
    BOOL done = [_system flush:file];
    close(file);
    return done;
}
// NO: there is a journal, but it cannot be read.
- (BOOL)load {
    _journal = nil;
    if (!lab_there(self.file)) return YES;
    NSData *data = [NSData dataWithContentsOfFile:self.file];
    id journal = data ? [NSPropertyListSerialization propertyListWithData:data options:NSPropertyListMutableContainers format:NULL error:NULL] : nil;
    if (![journal isKindOfClass:NSMutableDictionary.class] || ![journal[@"id"] isEqual:LAB_APP_ID]) return NO;
    for (NSString *key in @[@"state", @"bundle", @"data"])
        if (journal[key] && ![journal[key] isKindOfClass:NSString.class]) return NO;
    _journal = journal;
    return YES;
}
- (BOOL)save {   // the old one or the new one, never a half
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:_journal format:NSPropertyListXMLFormat_v1_0 options:0 error:NULL];
    NSString *fresh = [self.file stringByAppendingString:@".new"];
    if (![data writeToFile:fresh options:0 error:NULL] || ![self flushPath:fresh] || rename(fresh.fileSystemRepresentation, self.file.fileSystemRepresentation) ||
        ![self flushPath:_places.state]) {
        lab_say(@"the journal %@ cannot be written: %s", self.file, strerror(errno));
        return NO;
    }
    return YES;
}
- (BOOL)note:(NSString *)value for:(NSString *)key {
    _journal[key] = value;
    return [self save];
}

static NSString *lab_key(LabPart part) { return part == LabBundle ? @"bundle" : @"data"; }
static NSString *lab_name(LabPart part) { return part == LabBundle ? @"bundle container" : @"data container"; }
// A container is a folder of its own directly in the place for its kind, named by a UUID.
- (BOOL)isContainer:(NSString *)path of:(LabPart)part {
    struct stat s;
    return lab_same(path.stringByDeletingLastPathComponent, part == LabBundle ? _places.bundles : _places.data) &&
        [[NSUUID alloc] initWithUUIDString:path.lastPathComponent] && !lstat(path.fileSystemRepresentation, &s) && S_ISDIR(s.st_mode);
}

// LAB_OTHERS_CHANGED if an app other than ours is gone or elsewhere since `before`.
- (int)compare:(NSDictionary *)before with:(NSDictionary *)after {
    int changed = 0;
    NSUInteger others = 0;
    for (NSString *name in [before.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        if ([name isEqual:LAB_APP_ID]) continue;
        ++others;
        if (after[name] && lab_same(before[name], after[name])) continue;
        lab_say(@"LOOK: %@ was at %@ and is now %@", name, before[name], after[name] ?: @"not registered");
        ++changed;
    }
    if (!changed) lab_say(@"the other %lu apps are registered as before", (unsigned long)others);
    return changed ? LAB_OTHERS_CHANGED : LAB_OK;
}

- (NSString *)sourceProblem {
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[_places.source stringByAppendingPathComponent:@"Info.plist"]];
    if (![info[@"CFBundleIdentifier"] isEqual:LAB_APP_ID]) return [NSString stringWithFormat:@"its bundle id is %@, not %@", info[@"CFBundleIdentifier"], LAB_APP_ID];
    NSString *program = info[@"CFBundleExecutable"];
    if (![program isKindOfClass:NSString.class] || !program.length || [program containsString:@"/"] ||
        access([_places.source stringByAppendingPathComponent:program].fileSystemRepresentation, X_OK)) return @"it has no program";
    if (nftw(_places.source.fileSystemRepresentation, lab_plain_files, 8, FTW_PHYS)) return @"it holds something else than files and folders";
    return nil;
}

// Makes one container and writes down which. NO: it could not, or there was one already, which then stays as it is.
- (BOOL)make:(LabPart)part {
    if (![self note:@"creating" for:lab_key(part)]) return NO;
    BOOL existed = NO;
    NSString *path = [_system container:part create:YES existed:&existed];
    if (path && existed) {
        lab_say(@"there is already a %@ for %@ that this tool did not make; it stays as it is", lab_name(part), LAB_APP_ID);
        [_journal removeObjectForKey:lab_key(part)];
        [self save];
        return NO;
    }
    if (!path) { lab_say(@"iOS made no %@", lab_name(part)); return NO; }
    if (![self isContainer:path of:part]) {
        lab_say(@"iOS made the %@ in an unexpected place: %@", lab_name(part), path);
        return NO;
    }
    return [self note:lab_plain(path) for:lab_key(part)];
}

- (BOOL)copyApp {
    NSString *copy = [_journal[@"bundle"] stringByAppendingPathComponent:LAB_APP_COPY], *app = [self app];
    NSError *error = nil;
    NSFileManager *files = NSFileManager.defaultManager;
    if (![files copyItemAtPath:_places.source toPath:copy error:&error]) { lab_say(@"copying: %@", error.localizedDescription); return NO; }
    lab_owner = _places.owner;
    lab_group = _places.group;
    if (nftw(copy.fileSystemRepresentation, lab_own, 8, FTW_PHYS | FTW_DEPTH)) { lab_say(@"copying: owner and mode: %s", strerror(errno)); return NO; }
    if (![files contentsEqualAtPath:_places.source andPath:copy]) { lab_say(@"copying: the copy differs"); return NO; }
    for (NSString *name in [files enumeratorAtPath:copy])
        if (![self flushPath:[copy stringByAppendingPathComponent:name]]) { lab_say(@"copying: %@ is not on the storage", name); return NO; }
    if (![self flushPath:copy] || rename(copy.fileSystemRepresentation, app.fileSystemRepresentation) || ![self flushPath:_journal[@"bundle"]]) {
        lab_say(@"copying: %s", strerror(errno));
        return NO;
    }
    return YES;
}
- (NSString *)app { return [_journal[@"bundle"] stringByAppendingPathComponent:LAB_APP_FOLDER]; }

- (BOOL)registerOurs {
    NSArray *records = [_system describe];
    NSDictionary *record = records.firstObject;
    if (records.count != 1 || ![record isKindOfClass:NSDictionary.class] || ![record[@"CFBundleIdentifier"] isEqual:LAB_APP_ID] ||
        ![record[@"Path"] isKindOfClass:NSString.class] || !lab_same(record[@"Path"], [self app])) {
        lab_say(@"installd does not describe the app as expected (%lu records)", (unsigned long)records.count);
        return NO;
    }
    if (![self note:@"yes" for:@"registered"] || ![_system registerApp:record]) return NO;
    NSString *where = [_system apps][LAB_APP_ID];
    if (lab_same(where, [self app])) return YES;
    lab_say(@"LaunchServices took the app, but has it at %@", where ?: @"no place");
    return NO;
}

- (int)install {
    if (![self load]) { lab_say(@"the journal %@ is not readable; nothing was changed", self.file); return LAB_REFUSED; }
    if ([_journal[@"state"] isEqual:@"installed"]) { lab_say(@"already installed; remove it first"); return LAB_REFUSED; }
    if (_journal) { lab_say(@"an earlier run stopped halfway (%@); remove clears up after it", _journal[@"state"]); return LAB_REFUSED; }
    if (!lab_there(_places.source)) { lab_say(@"this image does not carry the test app"); return LAB_NOT_CARRIED; }
    NSString *problem = [self sourceProblem];
    if (problem) { lab_say(@"the image's app is not ours: %@", problem); return LAB_REFUSED; }
    NSDictionary *before = [_system apps];
    if (!before.count) { lab_say(@"iOS does not list its apps; nothing was changed"); return LAB_FAILED; }
    if (before[LAB_APP_ID]) { lab_say(@"%@ is already registered and this tool did not do that; nothing was changed", LAB_APP_ID); return LAB_REFUSED; }
    for (LabPart part = LabBundle; part <= LabData; ++part) {
        NSString *path = [_system container:part create:NO existed:NULL];
        if (path) { lab_say(@"there is a %@ for %@ that this tool did not make (%@); nothing was changed", lab_name(part), LAB_APP_ID, path); return LAB_REFUSED; }
    }

    _journal = [@{@"id": LAB_APP_ID, @"state": @"installing"} mutableCopy];
    if (![self save]) return LAB_FAILED;
    if (![self make:LabBundle] || ![self make:LabData] || ![self copyApp] || ![self registerOurs] || ![self note:@"installed" for:@"state"]) {
        lab_say(@"not installed; taking back what was made");
        int back = [self remove];
        if (back) lab_say(@"that did not finish either; run remove again");
        return LAB_FAILED;
    }
    lab_say(@"installed: %@", [self app]);
    return [self compare:before with:[_system apps]];
}

// Whether the container of this kind is one the journal lets us delete; *path is nil if it is gone already.
- (BOOL)ours:(LabPart)part path:(NSString **)path {
    NSString *noted = _journal[lab_key(part)], *now = [_system container:part create:NO existed:NULL];
    *path = nil;
    if (!noted) {   // never made, or found to be somebody else's
        if (now) lab_say(@"the %@ %@ is not from this tool and stays", lab_name(part), now);
        return YES;
    }
    if ([noted isEqual:@"creating"]) {
        // The run stopped between "it comes" and "it came". There was none before; one with foreign content is not ours all the same.
        if (!now) return YES;
        if (![self isContainer:now of:part]) { lab_say(@"the %@ is in an unexpected place (%@) and stays", lab_name(part), now); return NO; }
        if (part == LabBundle)
            for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:now error:NULL])
                if ([name hasSuffix:@".app"]) { lab_say(@"the bundle container %@ already holds %@ and stays", now, name); return NO; }
        *path = now;
        return YES;
    }
    if (now ? !lab_same(now, noted) : lab_there(noted)) {
        lab_say(@"the %@ is %@ for iOS and %@ in the journal; nothing was changed", lab_name(part), now ?: @"none", noted);
        return NO;
    }
    if (now && ![self isContainer:now of:part]) { lab_say(@"%@ is not a %@", now, lab_name(part)); return NO; }
    *path = now;
    return YES;
}

- (int)remove {
    if (![self load]) { lab_say(@"the journal %@ is not readable; nothing was changed", self.file); return LAB_REFUSED; }
    NSDictionary *before = [_system apps];
    if (!before.count) { lab_say(@"iOS does not list its apps; nothing was changed"); return LAB_FAILED; }
    NSString *where = before[LAB_APP_ID];
    if (!_journal) {
        if (where) { lab_say(@"%@ is registered, but this tool did not put it there; nothing was changed", LAB_APP_ID); return LAB_REFUSED; }
        lab_say(@"the test app is not installed");
        return LAB_OK;
    }
    NSString *paths[2] = {nil, nil};
    for (LabPart part = LabBundle; part <= LabData; ++part) {
        NSString *path = nil;
        if (![self ours:part path:&path]) return LAB_REFUSED;
        paths[part] = path;
    }
    // Registered in our container; or, after a stop between the two, with the container gone or as a mere placeholder of our own registering.
    BOOL mine = lab_below(where, paths[LabBundle]) || lab_below(where, _journal[@"bundle"]) || (where && !where.length && _journal[@"registered"]);
    if (where && !mine) { lab_say(@"%@ is registered at %@, which is not from this tool; nothing was changed", LAB_APP_ID, where); return LAB_REFUSED; }

    if (![self note:@"removing" for:@"state"]) return LAB_FAILED;
    if (paths[LabBundle] && ![_system stopProgramsBelow:paths[LabBundle]]) { lab_say(@"the app does not stop; run remove again"); return LAB_FAILED; }
    if (where && (![_system unregisterApp] || [_system apps][LAB_APP_ID])) { lab_say(@"LaunchServices still has the app; run remove again"); return LAB_FAILED; }
    for (LabPart part = LabBundle; part <= LabData; ++part) {
        if (!paths[part]) continue;
        if (![_system deleteContainer:part] || lab_there(paths[part]) || [_system container:part create:NO existed:NULL]) {
            lab_say(@"the %@ %@ is still there; run remove again", lab_name(part), paths[part]);
            return LAB_FAILED;
        }
    }
    NSDictionary *after = [_system apps];
    if (!after || after[LAB_APP_ID]) { lab_say(@"iOS still lists the app; run remove again"); return LAB_FAILED; }
    if (unlink(self.file.fileSystemRepresentation) || ![self flushPath:_places.state]) { lab_say(@"the journal stays: %s; run remove again", strerror(errno)); return LAB_FAILED; }
    _journal = nil;
    lab_say(@"removed: the app, its data and its registration");
    return [self compare:before with:after];
}

- (int)status {
    BOOL readable = [self load];
    printf("this image carries the test app: %s\n", lab_there(_places.source) ? "yes" : "no");
    printf("journal: %s\n", !readable ? "NOT READABLE" : _journal ? [_journal[@"state"] description].UTF8String : "none, not installed by this tool");
    for (LabPart part = LabBundle; part <= LabData; ++part) {
        NSString *path = [_system container:part create:NO existed:NULL];
        printf("%s: %s\n", lab_name(part).UTF8String, path ? path.UTF8String : "none");
    }
    NSDictionary *apps = [_system apps];
    if (!apps) printf("registered: not readable\n");
    else printf("registered: %s (%lu other apps)\n", [apps[LAB_APP_ID] ?: @"no" UTF8String], (unsigned long)(apps.count - (apps[LAB_APP_ID] ? 1 : 0)));
    return readable && apps ? LAB_OK : LAB_FAILED;
}
@end
