#include "Sailor.h"
#include "Platform/iOS/Window.h"
#include <TargetConditionals.h>
#import "PlayerView.h"
#import <Metal/Metal.h>
#include <mach/mach.h>

@interface SailorController : UIViewController
@end

@implementation SailorController
- (BOOL)prefersStatusBarHidden
{
	return YES;
}

- (BOOL)prefersHomeIndicatorAutoHidden
{
	return YES;
}
@end

namespace
{
	// Opt-in device diagnostics. The kernel high-water mark includes short
	// loading spikes between samples. Never poll or write during normal play.
	void SampleStartupMemory()
	{
		NSURL* cache = [NSFileManager.defaultManager URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask].firstObject;
		NSURL* report = [cache URLByAppendingPathComponent:@"SailorStartupMemory.json"];
		NSMutableArray* samples = [NSMutableArray array];
		const auto start = NSProcessInfo.processInfo.systemUptime;
		auto queue = dispatch_queue_create("sailor.startup-memory", DISPATCH_QUEUE_SERIAL);
		for (int seconds : { 1, 3, 5, 10, 15, 30, 60 })
		{
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, int64_t(seconds) * NSEC_PER_SEC), queue, ^{
				task_vm_info_data_t info{};
				mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
				if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS ||
					count < TASK_VM_INFO_REV3_COUNT)
				{
					return;
				}
				[samples addObject:@{ @"seconds": @(NSProcessInfo.processInfo.systemUptime - start),
					@"footprint": @(info.phys_footprint), @"peak": @(info.ledger_phys_footprint_peak) }];
				NSDictionary* data = @{ @"pid": @(NSProcessInfo.processInfo.processIdentifier), @"samples": samples };
				[[NSJSONSerialization dataWithJSONObject:data options:0 error:nullptr] writeToURL:report atomically:YES];
			});
		}
	}

	void RunPlayer(SailorPlayerView* view, NSURL* game, NSDictionary* launch)
	{
		NSDictionary* environment = launch[@"Environment"];
		for (NSString* key in environment)
		{
			setenv(key.UTF8String, [environment[key] UTF8String], 0);
		}
		if (const auto* sample = std::getenv("SAILOR_IOS_STARTUP_MEMORY"); sample && std::string_view(sample) == "1")
		{
			SampleStartupMemory();
		}
		// Both the asset catalog and the scene validator use Content-relative paths.
		NSString* world = launch[@"World"];
		const char* args[] = { "SailorPlayer", "--workspace", game.fileSystemRepresentation,
			"--world", world.UTF8String, "--noconsole", "--no-title-stats", nullptr };
		bool validateOnly = false;
#if TARGET_OS_SIMULATOR
		// Simulator reports a limited virtual Metal device independently of the
		// selected iPhone model. Exercise the real asset and scene validators
		// there without submitting unsupported indirect draws.
		const BOOL indirect = [MTLCreateSystemDefaultDevice() supportsFamily:MTLGPUFamilyApple3];
		NSURL* package = [game URLByAppendingPathComponent:@"GamePackage.json"];
		if (!indirect && [package checkResourceIsReachableAndReturnError:nullptr])
		{
			validateOnly = true;
			args[std::size(args) - 1] = "--validate-asset-catalog";
			dispatch_async(dispatch_get_main_queue(), ^{
				[view showMessage:@"Simulator GPU lacks indirect draws.\nChecking game assets and startup scene…"];
			});
		}
		else if (!std::getenv("SAILOR_SIMULATOR_AUDIO"))
		{
			// A headless simulator may have no working CoreAudio host.
			args[std::size(args) - 1] = "--null-audio";
		}
#endif
		const int32_t count = int32_t(std::size(args)) - (args[std::size(args) - 1] ? 0 : 1);
		const auto result = Sailor::App::Initialize(args, count);
		const bool ready = result == Sailor::EAppInitializationResult::Ready;
		if (ready)
		{
			dispatch_async(dispatch_get_main_queue(), ^{
				[view showMessage:nil];
			});
			Sailor::App::Start();
		}
		const bool valid = result == Sailor::EAppInitializationResult::Completed && !Sailor::App::GetExitCode();
		Sailor::App::Stop();
		const bool shutdown = Sailor::App::Shutdown();
		NSString* message = ready ? @"Session ended" : @"Unable to load game. Check the device log.";
		if (validateOnly)
		{
			message = valid && shutdown
				? @"Game assets and startup scene verified.\nSimulator GPU lacks indirect draws. Run on an iPhone."
				: @"Game validation failed. Check the Xcode log.";
			NSLog(@"%@", message);
		}
		dispatch_async(dispatch_get_main_queue(), ^{
			[view finishWithMessage:message];
		});
	}
}

@interface SailorScene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow* window;
@end

@implementation SailorScene
{
	SailorPlayerView* _player;
}

- (void)scene:(UIScene*)scene willConnectToSession:(UISceneSession*)session options:(UISceneConnectionOptions*)options
{
	UIWindowScene* windowScene = (UIWindowScene*)scene;
	self.window = [[UIWindow alloc] initWithWindowScene:windowScene];
	NSURL* game = [NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:@"Game" isDirectory:YES];
	NSDictionary* launch = [NSDictionary dictionaryWithContentsOfURL:[game URLByAppendingPathComponent:@"Player.plist"] error:nullptr];
	_player = [[SailorPlayerView alloc] initWithFrame:self.window.bounds launch:launch];
	SailorController* controller = [SailorController new];
	controller.view = _player;
	self.window.rootViewController = controller;
	[self.window makeKeyAndVisible];
	[_player layoutIfNeeded];
	if ([launch[@"Version"] integerValue] != 1 || ![launch[@"World"] length])
	{
		[_player finishWithMessage:@"Missing Game/Player.plist or startup world"];
		return;
	}
	[_player showMessage:[NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleDisplayName"]];

	// Keep UIKit's main run loop free for drawable and lifecycle callbacks.
	SailorPlayerView* player = _player;
	NSThread* thread = [[NSThread alloc] initWithBlock:^{
		@autoreleasepool
		{
			RunPlayer(player, game, launch);
		}
	}];
	thread.name = @"Sailor Main";
	thread.stackSize = 8 * 1024 * 1024;
	thread.qualityOfService = NSQualityOfServiceUserInteractive;
	[thread start];
}

- (void)sceneDidBecomeActive:(UIScene*)scene
{
	[_player activate];
}

- (void)sceneWillResignActive:(UIScene*)scene
{
	[_player deactivate];
}

- (void)sceneDidDisconnect:(UIScene*)scene
{
	[_player deactivate];
	Sailor::IOS::RequestClose();
}
@end

@interface SailorDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation SailorDelegate
- (void)applicationDidReceiveMemoryWarning:(UIApplication*)application
{
	Sailor::IOS::MemoryWarning.store(true, std::memory_order_relaxed);
}
@end

int main(int argc, char** argv)
{
	@autoreleasepool
	{
		return UIApplicationMain(argc, argv, nil, NSStringFromClass(SailorDelegate.class));
	}
}
