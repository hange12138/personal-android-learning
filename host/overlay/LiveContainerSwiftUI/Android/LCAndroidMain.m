// LCAndroidMain.m — registers the 安卓 tab the same way built-in AddOns do
// (see AddOns/LCSourceManagerAddOn). Dropped into the synchronized
// LiveContainerSwiftUI folder, so no pbxproj change is needed.
@import Foundation;
@import UIKit;
#import "../Utilities/LCUITweakHelper.h"

@interface LCAndroidRootViewController : UIViewController
@end

__attribute__((constructor))
static void LCAndroidRegisterTab(void) {
    [LCUITweakHelper registerTabBarItem:^UIViewController *{
        return [[NSClassFromString(@"LCAndroidRootViewController") alloc] init];
    } tag:@"android" tabBarText:@"安卓" tabBarSystemImage:@"play.rectangle.fill"];
}
