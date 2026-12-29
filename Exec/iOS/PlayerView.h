#pragma once

#import <UIKit/UIKit.h>

@interface SailorPlayerView : UIView
- (instancetype)initWithFrame:(CGRect)frame launch:(NSDictionary*)launch;
- (void)activate;
- (void)deactivate;
- (void)showMessage:(NSString*)message;
- (void)finishWithMessage:(NSString*)message;
@end
