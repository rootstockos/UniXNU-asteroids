// The lab installer's steps (LabAppCore.h) on a pretended phone: real folders below a temporary one, containers, installd and LaunchServices
// made up. Besides the ordinary way and every refusal, the phone "stops" before and after each single thing the installer does; what is there
// afterwards must be cleared up by remove, with everything else as it was.
#import "../LabAppCore.h"
#include <assert.h>

static NSString *const kOther = @"com.example.other";
#define CHECK(...) do { if (!(__VA_ARGS__)) { fprintf(stderr, "labapp_host.m:%d: %s\n", __LINE__, #__VA_ARGS__); exit(1); } } while (0)

@interface FakePhone : NSObject <LabSystem>
@property LabPlaces *places;
@property NSMutableDictionary *registered, *containers;   // id to folder; part to folder
@property int steps, stopAt, unregistered;                // the phone stops at step number stopAt
@property BOOL blind, noRecord, wrongRecord, refuse, elsewhere, lateContainer, stuck, running, loseOther, badPlace, keepContainer, placeholder;
@end
@implementation FakePhone
- (void)step { if (++_steps == _stopAt) @throw [NSException exceptionWithName:@"stop" reason:nil userInfo:nil]; }
- (NSDictionary *)apps { return _blind ? nil : [_registered copy]; }
- (NSString *)container:(LabPart)part create:(BOOL)create existed:(BOOL *)existed {
    NSString *path = _containers[@(part)];
    if (create && _lateContainer && part == LabData && !path) path = _containers[@(part)] = [self folder:part];
    if (existed) *existed = path != nil;
    if (path || !create) return path;
    [self step];
    path = _containers[@(part)] = [self folder:part];
    [self step];
    return path;
}
- (NSString *)folder:(LabPart)part {
    NSString *path = [part == LabBundle ? _places.bundles : _places.data stringByAppendingPathComponent:_badPlace ? @"Shared" : NSUUID.UUID.UUIDString];
    CHECK([NSFileManager.defaultManager createDirectoryAtPath:path withIntermediateDirectories:YES attributes:nil error:NULL]);
    CHECK([@"made by containermanagerd" writeToFile:[path stringByAppendingPathComponent:@".metadata.plist"] atomically:NO encoding:NSUTF8StringEncoding error:NULL]);
    return path;
}
- (BOOL)deleteContainer:(LabPart)part {
    if (_keepContainer) return NO;
    [self step];
    if (_containers[@(part)]) CHECK([NSFileManager.defaultManager removeItemAtPath:_containers[@(part)] error:NULL]);
    [_containers removeObjectForKey:@(part)];
    [self step];
    return YES;
}
- (NSArray *)describe {
    if (_noRecord) return nil;
    NSString *app = [_containers[@(LabBundle)] stringByAppendingPathComponent:LAB_APP_FOLDER];
    CHECK(_containers[@(LabData)] && lab_there([app stringByAppendingPathComponent:@"LabCard"]));   // installd refuses an app without data container
    return @[@{@"CFBundleIdentifier": _wrongRecord ? kOther : LAB_APP_ID, @"Path": app}];
}
- (BOOL)registerApp:(NSDictionary *)record {
    CHECK([record[@"CFBundleIdentifier"] isEqual:LAB_APP_ID]);
    if (_refuse) return NO;
    [self step];
    _registered[LAB_APP_ID] = _placeholder ? @"" : _elsewhere ? @"/private/var/elsewhere/LabCard.app" : record[@"Path"];
    if (_loseOther) [_registered removeObjectForKey:kOther];
    [self step];
    return !_placeholder;
}
- (BOOL)unregisterApp {
    CHECK(_registered[LAB_APP_ID]);
    [self step];
    ++_unregistered;
    [_registered removeObjectForKey:LAB_APP_ID];
    [self step];
    return YES;
}
- (BOOL)stopProgramsBelow:(NSString *)folder { CHECK(lab_same(folder, _containers[@(LabBundle)])); _running = NO; return !_stuck; }
- (BOOL)flush:(int)file { CHECK(file >= 0); [self step]; return YES; }
@end

static NSString *top;
static int number;
static FakePhone *new_phone(void) {
    FakePhone *phone = [FakePhone new];
    LabPlaces *places = [LabPlaces new];
    NSString *root = [top stringByAppendingPathComponent:[NSString stringWithFormat:@"%d", ++number]];
    places.source = [root stringByAppendingPathComponent:@"image/LabCard.app"];
    places.state = [root stringByAppendingPathComponent:@"state"];
    places.bundles = [root stringByAppendingPathComponent:@"bundles"];
    places.data = [root stringByAppendingPathComponent:@"data"];
    places.owner = getuid();
    places.group = getgid();
    NSFileManager *files = NSFileManager.defaultManager;
    for (NSString *path in @[[places.source stringByAppendingPathComponent:@"_CodeSignature"], places.state, places.bundles, places.data])
        CHECK([files createDirectoryAtPath:path withIntermediateDirectories:YES attributes:nil error:NULL]);
    CHECK([@{@"CFBundleIdentifier": LAB_APP_ID, @"CFBundleExecutable": @"LabCard"} writeToFile:[places.source stringByAppendingPathComponent:@"Info.plist"] atomically:NO]);
    CHECK([@"program" writeToFile:[places.source stringByAppendingPathComponent:@"LabCard"] atomically:NO encoding:NSUTF8StringEncoding error:NULL]);
    CHECK([@"seal" writeToFile:[places.source stringByAppendingPathComponent:@"_CodeSignature/CodeResources"] atomically:NO encoding:NSUTF8StringEncoding error:NULL]);
    CHECK(!chmod([places.source stringByAppendingPathComponent:@"LabCard"].fileSystemRepresentation, 0755));
    phone.places = places;
    phone.registered = [@{kOther: @"/private/var/containers/Bundle/Application/X/Other.app", @"com.apple.Preferences": @"/Applications/Preferences.app"} mutableCopy];
    phone.containers = [NSMutableDictionary dictionary];
    return phone;
}
// A new object each time, as every run of the program is one: only the journal remembers.
static LabInstaller *tool(FakePhone *phone) { return [[LabInstaller alloc] initWithSystem:phone places:phone.places]; }
static NSUInteger count(NSString *folder) { return [NSFileManager.defaultManager contentsOfDirectoryAtPath:folder error:NULL].count; }
static BOOL clean(FakePhone *phone) {
    return !phone.containers.count && !count(phone.places.bundles) && !count(phone.places.data) && !phone.registered[LAB_APP_ID] && phone.registered.count == 2 &&
        !lab_there([phone.places.state stringByAppendingPathComponent:@"journal.plist"]);
}
static NSDictionary *journal(FakePhone *phone) { return [NSDictionary dictionaryWithContentsOfFile:[phone.places.state stringByAppendingPathComponent:@"journal.plist"]]; }

static void ordinary(void) {
    FakePhone *phone = new_phone();
    CHECK([tool(phone) remove] == LAB_OK && clean(phone));   // nothing there
    CHECK([tool(phone) install] == LAB_OK);
    NSString *app = [phone.containers[@(LabBundle)] stringByAppendingPathComponent:LAB_APP_FOLDER];
    struct stat s;
    CHECK(lab_same(phone.registered[LAB_APP_ID], app) && [NSFileManager.defaultManager contentsEqualAtPath:app andPath:phone.places.source]);
    CHECK(!stat([app stringByAppendingPathComponent:@"LabCard"].fileSystemRepresentation, &s) && (s.st_mode & 0777) == 0755);
    CHECK(!stat([app stringByAppendingPathComponent:@"Info.plist"].fileSystemRepresentation, &s) && (s.st_mode & 0777) == 0644);
    CHECK(count(phone.containers[@(LabBundle)]) == 2 && [journal(phone)[@"state"] isEqual:@"installed"]);
    CHECK([tool(phone) install] == LAB_REFUSED && lab_same(phone.registered[LAB_APP_ID], app));   // twice
    phone.running = YES;
    CHECK([tool(phone) remove] == LAB_OK && clean(phone) && !phone.running && phone.unregistered == 1);
    CHECK([tool(phone) install] == LAB_OK && [tool(phone) remove] == LAB_OK && clean(phone));     // and again

    CHECK([tool(phone) install] == LAB_OK);   // iOS has forgotten the app, as after a rebuilt database
    [phone.registered removeObjectForKey:LAB_APP_ID];
    CHECK([tool(phone) remove] == LAB_OK && clean(phone));
    CHECK([tool(phone) install] == LAB_OK);   // the image no longer carries it
    CHECK([NSFileManager.defaultManager removeItemAtPath:phone.places.source error:NULL]);
    CHECK([tool(phone) remove] == LAB_OK && clean(phone));
    CHECK([tool(phone) install] == LAB_NOT_CARRIED && clean(phone));
}

static void refusals(void) {
    FakePhone *phone = new_phone();   // somebody else's app under our id
    phone.registered[LAB_APP_ID] = @"/private/var/containers/Bundle/Application/Y/Theirs.app";
    CHECK([tool(phone) install] == LAB_REFUSED && [tool(phone) remove] == LAB_REFUSED && !phone.unregistered && !phone.containers.count && !journal(phone));

    for (LabPart part = LabBundle; part <= LabData; ++part) {   // a container under our id
        phone = new_phone();
        NSString *theirs = phone.containers[@(part)] = [phone folder:part];
        CHECK([tool(phone) install] == LAB_REFUSED && [tool(phone) remove] == LAB_OK && lab_there(theirs) && phone.containers.count == 1 && !journal(phone));
    }
    phone = new_phone();   // one that turns up between the look and the making
    phone.lateContainer = YES;
    CHECK([tool(phone) install] == LAB_FAILED && phone.containers.count == 1 && lab_there(phone.containers[@(LabData)]) && !count(phone.places.bundles) && !journal(phone));

    phone = new_phone();   // the image's app has another id, no program, or a link in it
    NSString *info = [phone.places.source stringByAppendingPathComponent:@"Info.plist"];
    CHECK([@{@"CFBundleIdentifier": kOther, @"CFBundleExecutable": @"LabCard"} writeToFile:info atomically:NO]);
    CHECK([tool(phone) install] == LAB_REFUSED && clean(phone));
    CHECK([@{@"CFBundleIdentifier": LAB_APP_ID, @"CFBundleExecutable": @"../LabCard"} writeToFile:info atomically:NO]);
    CHECK([tool(phone) install] == LAB_REFUSED && clean(phone));
    phone = new_phone();
    CHECK(!symlink("/etc/hosts", [phone.places.source stringByAppendingPathComponent:@"link"].fileSystemRepresentation));
    CHECK([tool(phone) install] == LAB_REFUSED && clean(phone));

    phone = new_phone();   // iOS does not list its apps: no change in either direction
    phone.blind = YES;
    CHECK([tool(phone) install] == LAB_FAILED);
    phone.blind = NO;
    CHECK(clean(phone) && [tool(phone) install] == LAB_OK);
    phone.blind = YES;
    CHECK([tool(phone) remove] == LAB_FAILED && phone.containers.count == 2);
    phone.blind = NO;

    NSString *file = [phone.places.state stringByAppendingPathComponent:@"journal.plist"];   // a journal that is not one, or names another folder
    NSMutableDictionary *noted = [journal(phone) mutableCopy];
    CHECK([@"nonsense" writeToFile:file atomically:NO encoding:NSUTF8StringEncoding error:NULL]);
    CHECK([tool(phone) remove] == LAB_REFUSED && [tool(phone) install] == LAB_REFUSED && phone.containers.count == 2 && phone.registered[LAB_APP_ID]);
    NSString *right = noted[@"bundle"];
    noted[@"bundle"] = [phone.places.bundles stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
    CHECK([noted writeToFile:file atomically:NO] && [tool(phone) remove] == LAB_REFUSED && phone.containers.count == 2);
    noted[@"bundle"] = right;
    CHECK([noted writeToFile:file atomically:NO]);
    NSString *where = phone.registered[LAB_APP_ID];
    phone.registered[LAB_APP_ID] = @"/private/var/containers/Bundle/Application/Y/Theirs.app";   // registered somewhere else since
    CHECK([tool(phone) remove] == LAB_REFUSED && phone.containers.count == 2 && !phone.unregistered);
    phone.registered[LAB_APP_ID] = where;
    phone.stuck = YES;
    CHECK([tool(phone) remove] == LAB_FAILED && phone.registered[LAB_APP_ID] && phone.containers.count == 2);
    phone.stuck = NO;
    phone.keepContainer = YES;
    CHECK([tool(phone) remove] == LAB_FAILED && phone.containers.count == 2 && journal(phone));
    phone.keepContainer = NO;
    CHECK([tool(phone) remove] == LAB_OK && clean(phone));
}

static void failures(void) {   // whatever iOS refuses, what was made goes away again
    for (NSString *what in @[@"noRecord", @"wrongRecord", @"refuse", @"placeholder"]) {
        FakePhone *phone = new_phone();
        [phone setValue:@YES forKey:what];
        CHECK([tool(phone) install] == LAB_FAILED && clean(phone));
    }
    FakePhone *phone = new_phone();   // iOS puts the app elsewhere: not ours to take away, so all of it stays for a look
    phone.elsewhere = YES;
    CHECK([tool(phone) install] == LAB_FAILED && !phone.unregistered && phone.containers.count == 2 && journal(phone));
    phone = new_phone();   // a container in a place where none belongs is not deleted
    phone.badPlace = YES;
    CHECK([tool(phone) install] == LAB_FAILED && phone.containers.count == 1 && lab_there(phone.containers[@(LabBundle)]));
    phone = new_phone();   // another app is gone afterwards: said, not hidden
    phone.loseOther = YES;
    CHECK([tool(phone) install] == LAB_OTHERS_CHANGED);
}

static BOOL stopped(FakePhone *phone, int at, int (^run)(void)) {   // YES if the phone stopped on the way
    phone.steps = 0;
    phone.stopAt = at;
    BOOL stop = NO;
    @try { CHECK(run() == LAB_OK); } @catch (NSException *exception) { CHECK([exception.name isEqual:@"stop"]); stop = YES; }
    phone.stopAt = 0;
    return stop;
}
static void stops(void) {
    int installs = 0, removals = 0, twice = 0;
    for (int at = 1;; ++at) {
        FakePhone *phone = new_phone();
        if (!stopped(phone, at, ^{ return [tool(phone) install]; })) break;
        ++installs;
        if (journal(phone)) CHECK([tool(phone) install] == LAB_REFUSED);   // it does not go on over a half install
        for (int second = 1; second < at + 2; second += 3) {               // and the clearing up may stop as well
            if (stopped(phone, second, ^{ return [tool(phone) remove]; })) ++twice;
        }
        CHECK([tool(phone) remove] == LAB_OK && clean(phone) && [tool(phone) install] == LAB_OK);
    }
    for (int at = 1;; ++at) {
        FakePhone *phone = new_phone();
        CHECK([tool(phone) install] == LAB_OK);
        if (!stopped(phone, at, ^{ return [tool(phone) remove]; })) break;
        ++removals;
        CHECK([tool(phone) remove] == LAB_OK && clean(phone));
    }
    CHECK(installs > 15 && removals > 5 && twice > 15);
    printf("labapp: ok (stopped at %d places of install, %d of remove, %d times while clearing up)\n", installs, removals, twice);
}

int main(int argc, char **argv) { @autoreleasepool {
    CHECK(argc == 2);
    top = @(argv[1]);
    CHECK(!mkdir(argv[1], 0700));
    ordinary();
    refusals();
    failures();
    stops();
    return 0;
}}
