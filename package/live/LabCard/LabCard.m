// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lab Card: the test app of the lab images. An ordinary arm64 app: UIKit draws the text, Metal the band in the middle. Every start adds a line
// to Documents/starts.txt in the app's own container and shows the lines of the starts before, so a restart shows whether the data stayed.
#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <fcntl.h>
#include <unistd.h>
#if __has_feature(ptrauth_calls)
#error "build this one for arm64, not arm64e"
#endif

static NSString *starts_path(void) {
    return [NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject stringByAppendingPathComponent:@"starts.txt"];
}
// Adds this start's line; what was there before comes back, and *problem says what went wrong, if anything.
static NSArray<NSString *> *add_start(NSString **problem) {
    NSString *text = [NSString stringWithContentsOfFile:starts_path() encoding:NSUTF8StringEncoding error:NULL] ?: @"";
    NSMutableArray *lines = [[text componentsSeparatedByString:@"\n"] mutableCopy];
    [lines removeObject:@""];
    NSDateFormatter *format = [NSDateFormatter new];
    format.dateFormat = @"yyyy-MM-dd HH:mm:ss";
    NSData *line = [[NSString stringWithFormat:@"start %lu  %@\n", (unsigned long)lines.count + 1, [format stringFromDate:NSDate.date]] dataUsingEncoding:NSUTF8StringEncoding];
    int file = open(starts_path().fileSystemRepresentation, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (file < 0 || write(file, line.bytes, line.length) != (ssize_t)line.length || fsync(file)) *problem = @(strerror(errno));
    if (file >= 0) close(file);
    return lines;
}

// A band whose colour moves, which needs no shader, and in it a triangle, which needs iOS to compile one: the label says how far it came.
@interface BandView : UIView
@property (readonly) NSString *report;
@property (nonatomic) BOOL running;
@end
@implementation BandView {
    id<MTLCommandQueue> _queue;
    id<MTLRenderPipelineState> _pipeline;
    CADisplayLink *_link;
}
+ (Class)layerClass { return CAMetalLayer.class; }
- (instancetype)initWithFrame:(CGRect)frame {
    if (!(self = [super initWithFrame:frame])) return nil;
    CAMetalLayer *layer = (CAMetalLayer *)self.layer;
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    _queue = [device newCommandQueue];
    if (!device) { _report = @"no Metal device"; return self; }
    NSString *code = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "struct P { float4 at [[position]]; float3 colour; };\n"
        "vertex P corner(uint i [[vertex_id]], constant float2 &turn [[buffer(0)]], constant float &wide [[buffer(1)]]) {\n"
        "  float a = float(i) * 2.0944; float2 p = float2(cos(a), sin(a)) * 0.8;\n"
        "  p = float2(p.x * turn.x - p.y * turn.y, p.x * turn.y + p.y * turn.x);\n"
        "  P o; o.at = float4(p.x / wide, p.y, 0, 1); o.colour = float3(i == 0, i == 1, i == 2) * 0.8 + 0.2; return o; }\n"
        "fragment float4 fill(P p [[stage_in]]) { return float4(p.colour, 1); }\n";
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:code options:nil error:&error];
    if (library) {
        MTLRenderPipelineDescriptor *how = [MTLRenderPipelineDescriptor new];
        how.vertexFunction = [library newFunctionWithName:@"corner"];
        how.fragmentFunction = [library newFunctionWithName:@"fill"];
        how.colorAttachments[0].pixelFormat = layer.pixelFormat;
        _pipeline = [device newRenderPipelineStateWithDescriptor:how error:&error];
    }
    _report = [NSString stringWithFormat:@"%@: %@", device.name, _pipeline ? @"colour and triangle" : [NSString stringWithFormat:@"colour only, no shader (%@)", error.localizedDescription]];
    return self;
}
- (void)layoutSubviews {
    [super layoutSubviews];
    CGFloat scale = self.traitCollection.displayScale;
    ((CAMetalLayer *)self.layer).drawableSize = CGSizeMake(self.bounds.size.width * scale, self.bounds.size.height * scale);
}
- (void)setRunning:(BOOL)running {
    if (running == _running) return;
    _running = running;
    [_link invalidate];
    _link = nil;
    if (!running || !_queue) return;
    _link = [CADisplayLink displayLinkWithTarget:self selector:@selector(draw:)];
    [_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}
- (void)draw:(CADisplayLink *)link {
    CAMetalLayer *layer = (CAMetalLayer *)self.layer;
    if (layer.drawableSize.width < 1 || layer.drawableSize.height < 1) return;
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    if (!drawable) return;
    double now = link.timestamp;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.35 + 0.15 * sin(now), 0.45 + 0.15 * cos(now), 1);
    id<MTLCommandBuffer> commands = [_queue commandBuffer];
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (_pipeline) {
        float turn[2] = {(float)cos(now), (float)sin(now)}, wide = (float)(layer.drawableSize.width / layer.drawableSize.height);
        [encoder setRenderPipelineState:_pipeline];
        [encoder setVertexBytes:turn length:sizeof turn atIndex:0];
        [encoder setVertexBytes:&wide length:sizeof wide atIndex:1];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [encoder endEncoding];
    [commands presentDrawable:drawable];
    [commands commit];
}
@end

@interface CardController : UIViewController
@property (readonly) BandView *band;
@end
@implementation CardController { NSInteger _taps; }
static UILabel *label(NSString *text, UIFont *font, UIColor *colour) {
    UILabel *label = [UILabel new];
    label.text = text;
    label.font = font;
    label.textColor = colour;
    label.numberOfLines = 0;
    return label;
}
- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = UIColor.systemBackgroundColor;
    static NSArray<NSString *> *before;   // one start is one line, however often a window opens
    static NSString *problem;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ NSString *said = nil; before = add_start(&said); problem = said; });
    NSArray *last = before.count > 8 ? [before subarrayWithRange:NSMakeRange(before.count - 8, 8)] : before;
    NSString *earlier = problem ? [@"the line of this start was not written: " stringByAppendingString:problem] :
        before.count ? [@"Kept from earlier starts:\n" stringByAppendingString:[last componentsJoinedByString:@"\n"]] :
        @"Nothing kept from an earlier start. Close the app and open it again.";
    _band = [BandView new];
    _band.layer.cornerRadius = 16;
    _band.clipsToBounds = YES;
    __weak CardController *me = self;
    UIButton *button = [UIButton buttonWithConfiguration:UIButtonConfiguration.filledButtonConfiguration primaryAction:nil];
    [button setTitle:@"Tap: 0" forState:UIControlStateNormal];
    __weak UIButton *it = button;
    [button addAction:[UIAction actionWithHandler:^(UIAction *action) {
        (void)action;
        CardController *card = me;
        if (card) [it setTitle:[NSString stringWithFormat:@"Tap: %ld", (long)++card->_taps] forState:UIControlStateNormal];
    }] forControlEvents:UIControlEventTouchUpInside];
    UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[
        label(@"Lab Card", [UIFont systemFontOfSize:34 weight:UIFontWeightBold], UIColor.labelColor),
        label([NSString stringWithFormat:@"Start %lu", (unsigned long)before.count + 1], [UIFont systemFontOfSize:22], UIColor.labelColor),
        _band, label(_band.report, [UIFont systemFontOfSize:13], UIColor.secondaryLabelColor), button,
        label(earlier, [UIFont monospacedSystemFontOfSize:14 weight:UIFontWeightRegular], problem ? UIColor.systemRedColor : UIColor.labelColor)]];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.spacing = 16;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:stack];
    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [stack.topAnchor constraintEqualToAnchor:safe.topAnchor constant:24],
        [stack.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:24],
        [stack.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-24],
        [_band.heightAnchor constraintEqualToConstant:200]]];
}
@end

@interface CardScene : UIResponder <UIWindowSceneDelegate>
@property (nonatomic) UIWindow *window;
@end
@implementation CardScene
- (CardController *)card { return (CardController *)self.window.rootViewController; }
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    (void)session; (void)options;
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [CardController new];
    [self.window makeKeyAndVisible];
}
- (void)sceneWillEnterForeground:(UIScene *)scene { (void)scene; self.card.band.running = YES; }
- (void)sceneDidEnterBackground:(UIScene *)scene { (void)scene; self.card.band.running = NO; }   // no GPU work in the background
@end

@interface CardApp : UIResponder <UIApplicationDelegate>
@end
@implementation CardApp
- (UISceneConfiguration *)application:(UIApplication *)application configurationForConnectingSceneSession:(UISceneSession *)session
    options:(UISceneConnectionOptions *)options {
    (void)application; (void)options;
    UISceneConfiguration *configuration = [UISceneConfiguration configurationWithName:nil sessionRole:session.role];
    configuration.delegateClass = CardScene.class;
    return configuration;
}
@end

int main(int argc, char **argv) { @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(CardApp.class)); } }
