// SPDX-License-Identifier: GPL-2.0-or-later
#import <UIKit/UIKit.h>
#include "measure.hpp"

@interface Reference : UIViewController
@end
@implementation Reference {
    UIButton *_quick;
    UIButton *_repeat;
    UITextView *_result;
    BOOL _aborted;
}
- (UIButton *)button:(NSString *)title {
    UIButton *b=[UIButton buttonWithType:UIButtonTypeSystem];
    UIButtonConfiguration *style=[UIButtonConfiguration filledButtonConfiguration];
    style.title=title;
    style.buttonSize=UIButtonConfigurationSizeLarge;
    style.baseBackgroundColor=[UIColor colorWithRed:.29 green:.88 blue:.75 alpha:1];
    style.baseForegroundColor=[UIColor blackColor];
    b.configuration=style;
    [b addTarget:self action:@selector(run:) forControlEvents:UIControlEventTouchUpInside];
    [b.heightAnchor constraintEqualToConstant:52].active=YES;
    return b;
}
- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor=[UIColor colorWithRed:.055 green:.09 blue:.14 alpha:1];
    UILabel *label=[UILabel new];
    label.text=@"Native CPU & RAM";
    label.font=[UIFont boldSystemFontOfSize:26];
    label.textColor=[UIColor whiteColor];
    _quick=[self button:@"Quick run"];
    _repeat=[self button:@"3 passes"];
    UIStackView *actions=[[UIStackView alloc] initWithArrangedSubviews:@[_quick,_repeat]];
    actions.spacing=10;
    actions.distribution=UIStackViewDistributionFillEqually;
    _result=[UITextView new];
    _result.editable=NO;
    _result.font=[UIFont monospacedSystemFontOfSize:15 weight:UIFontWeightRegular];
    _result.textColor=[UIColor whiteColor];
    _result.backgroundColor=UIColor.clearColor;
    _result.text=@"Run directly on iOS with Windows shut down. Keep the app open.\n\nTests 1, 4, 5 and 6 workers, then RAM copy and random reads. iOS schedules the threads.\n\nUse 3 passes for medians. Reports stay in Files under On My iPhone > CPU Reference.";
    UIStackView *stack=[[UIStackView alloc] initWithArrangedSubviews:@[label,actions,_result]];
    stack.axis=UILayoutConstraintAxisVertical;
    stack.spacing=15;
    stack.translatesAutoresizingMaskIntoConstraints=NO;
    [self.view addSubview:stack];
    UILayoutGuide *safe=self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [stack.topAnchor constraintEqualToAnchor:safe.topAnchor constant:15],
        [stack.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-10],
        [stack.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:16],
        [stack.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-16]]];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(interrupted:) name:UIApplicationWillResignActiveNotification object:nil];
}
- (void)interrupted:(NSNotification *)note { _aborted=YES; }
- (void)run:(UIButton *)sender {
    const bool deep=sender==_repeat;
    _aborted=NO;
    _quick.enabled=_repeat.enabled=NO;
    _result.text=@"Running. Keep this screen open.";
    NSProcessInfo *proc=NSProcessInfo.processInfo;
    const long start=(long)proc.thermalState;
    const long power=proc.lowPowerModeEnabled;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
        std::string rows;
        std::string summary=Ref::measure(deep,(unsigned)proc.processorCount,rows);
        NSString *result=[NSString stringWithUTF8String:summary.c_str()];
        NSString *data=[NSString stringWithUTF8String:rows.c_str()];
        dispatch_async(dispatch_get_main_queue(),^{
            self->_quick.enabled=self->_repeat.enabled=YES;
            if(self->_aborted){self->_result.text=@"Interrupted. Tap again when ready.";return;}
            NSString *csv=[data stringByAppendingFormat:@"0,thermal_start,%ld,state\n0,thermal_end,%ld,state\n0,low_power_mode,%ld,state\n0,failed_checks,0.000000,count\n",start,(long)proc.thermalState,power];
            NSURL *dir=[NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask].firstObject;
            NSString *filename=[NSString stringWithFormat:@"Native-%@-%.0f.csv",deep?@"Deep":@"Quick",NSDate.date.timeIntervalSince1970*1000];
            NSError *error=nil;
            BOOL saved=[csv writeToURL:[dir URLByAppendingPathComponent:filename] atomically:YES encoding:NSUTF8StringEncoding error:&error];
            self->_result.text=[NSString stringWithFormat:@"%@\n\n%@\n%@\n\n%@",deep?@"Three-pass medians":@"Quick run",result,(power||start||proc.thermalState)?@"Power saving or elevated temperature. Repeat when cool.":@"Normal temperature at start and end.",saved?filename:error.localizedDescription];
        });
    });
}
@end
@interface Scene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic,strong) UIWindow *window;
@end
@implementation Scene
- (void)scene:(UIScene *)s willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    self.window=[[UIWindow alloc] initWithWindowScene:(UIWindowScene *)s];
    self.window.rootViewController=[Reference new];
    [self.window makeKeyAndVisible];
}
@end
@interface App : UIResponder <UIApplicationDelegate>
@end
@implementation App
- (UISceneConfiguration *)application:(UIApplication *)app configurationForConnectingSceneSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    UISceneConfiguration *config=[[UISceneConfiguration alloc] initWithName:@"Default" sessionRole:session.role];
    config.delegateClass=Scene.class; return config;
}
@end
int main(int argc,char** argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(App.class)); }
}
