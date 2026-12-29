#include "Platform/iOS/Window.h"
#include "Platform/iOS/Motion.h"
#import "PlayerView.h"
#import <CoreMotion/CoreMotion.h>
#import <QuartzCore/CAMetalLayer.h>

namespace
{
	using Event = Sailor::Platform::InputEvent;
	namespace IOS = Sailor::IOS;

	void Key(uint32_t key, bool pressed)
	{
		Event event{ Event::Type::Key };
		event.m_key = key;
		event.m_bIsPressed = pressed;
		IOS::EnqueueInput(std::move(event));
	}

	void Tap(uint32_t key)
	{
		Key(key, true);
		Key(key, false);
	}

	NSString* ControlLabel(NSString* label)
	{
		return [NSBundle.mainBundle localizedStringForKey:label value:label table:@"Controls"];
	}

	UIAction* Shortcut(NSDictionary* binding)
	{
		const uint32_t key = [binding[@"Key"] characterAtIndex:0];
		NSString* title = ControlLabel(binding[@"Label"]);
		return [UIAction actionWithTitle:title image:nil identifier:nil handler:^(UIAction*) {
			Tap(key);
		}];
	}

	void Look(UITouch* touch, UIView* view)
	{
		const CGPoint current = [touch locationInView:view];
		const CGPoint previous = [touch previousLocationInView:view];
		IOS::AddLookDelta((current.x - previous.x) * 2, (current.y - previous.y) * 2);
	}

	void Pointer(CGPoint pixel, int button, bool pressed)
	{
		Event event{ button < 0 ? Event::Type::MousePos : Event::Type::MouseButton };
		event.m_x = pixel.x;
		event.m_y = pixel.y;
		event.m_button = button;
		event.m_bIsPressed = pressed;
		IOS::EnqueueInput(std::move(event));
	}

	constexpr CGFloat StickRadius = 49;
	constexpr NSInteger Fire = 256, Aim = 257;
	constexpr uint32_t Movement[] = { 'W', 'A', 'S', 'D', 0x10 };
}

@implementation SailorPlayerView
{
	UILabel* _message;
	CGFloat _limit;
	BOOL _captured;
	BOOL _finished;
	NSTimer* _captureTimer;
	CMMotionManager* _motion;
	NSOperationQueue* _motionQueue;
	uint64_t _motionStream;
	CGPoint _aimTravel;
	BOOL _aimDragging;
	UIView* _base;
	UIView* _knob;
	NSMutableArray<UIButton*>* _buttons;
	UITouch* _movement;
	UITouch* _look;
	UITouch* _pointer;
	bool _held[std::size(Movement)];
}

+ (Class)layerClass
{
	return CAMetalLayer.class;
}

- (instancetype)initWithFrame:(CGRect)frame launch:(NSDictionary*)launch
{
	self = [super initWithFrame:frame];
	if (self)
	{
		self.multipleTouchEnabled = YES;
		self.opaque = YES;
		self.backgroundColor = UIColor.blackColor;
		_limit = [launch[@"MaxDimension"] doubleValue];
		_message = [[UILabel alloc] initWithFrame:self.bounds];
		_message.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
		_message.textAlignment = NSTextAlignmentCenter;
		_message.numberOfLines = 0;
		_message.textColor = UIColor.whiteColor;
		_message.font = [UIFont monospacedSystemFontOfSize:18 weight:UIFontWeightMedium];
		[self addSubview:_message];
		if ([launch[@"Controls"] isEqualToString:@"fps"])
		{
			[self createControls:launch[@"Shortcuts"]];
		}
		[self setNeedsLayout];
	}
	return self;
}

- (void)showMessage:(NSString*)message
{
	_message.text = message;
	_message.hidden = message == nil;
	self.userInteractionEnabled = message == nil;
}

- (void)finishWithMessage:(NSString*)message
{
	_finished = YES;
	[self deactivate];
	[self showMessage:message];
}

- (void)activate
{
	if (_finished)
	{
		return;
	}
	UIApplication.sharedApplication.idleTimerDisabled = YES;
	IOS::SetForeground(true);
	if (_buttons && !_captureTimer)
	{
		IOS::Motion.SetAvailable(_motion.isDeviceMotionAvailable);
		__weak SailorPlayerView* view = self;
		_captureTimer = [NSTimer scheduledTimerWithTimeInterval:1.0 / 30 repeats:YES block:^(NSTimer* timer) {
			[view refreshControls];
		}];
	}
}

- (void)deactivate
{
	UIApplication.sharedApplication.idleTimerDisabled = NO;
	[_captureTimer invalidate];
	_captureTimer = nil;
	IOS::SetForeground(false);
	[self refreshControls];
	_pointer = nil;
}

- (void)layoutSubviews
{
	[super layoutSubviews];
	const CGSize size = self.bounds.size;
	if (size.width <= 0 || size.height <= 0)
	{
		return;
	}
	const CGFloat native = self.traitCollection.displayScale;
	const CGFloat scale = _limit > 0 ? MIN(native, _limit / MAX(size.width, size.height)) : native;
	CAMetalLayer* layer = (CAMetalLayer*)self.layer;
	const CGSize pixels = CGSizeMake(round(size.width * scale), round(size.height * scale));
	layer.magnificationFilter = kCAFilterLinear;
	layer.contentsScale = scale;
	layer.drawableSize = pixels;
	IOS::AttachSurface((__bridge void*)layer, pixels.width, pixels.height);
	if (!_buttons)
	{
		return;
	}
	const CGRect safe = UIEdgeInsetsInsetRect(self.bounds, self.safeAreaInsets);
	const CGFloat right = CGRectGetMaxX(safe) - 34;
	const CGFloat bottom = CGRectGetMaxY(safe) - 56;
	_base.center = CGPointMake(CGRectGetMinX(safe) + 94, bottom - 44);
	_knob.center = _base.center;
	const CGPoint anchors[] = {
		{right - 45, bottom - 40}, {right - 121, bottom - 68}, {right, bottom - 111},
		{right - 119, bottom}, {right - 177, bottom}, {right - 69, bottom - 120},
		{right - 179, bottom - 64}, {right, CGRectGetMinY(safe) + 32}
	};
	for (NSUInteger i = 0; i < _buttons.count; ++i)
	{
		_buttons[i].center = anchors[i];
	}
}

- (void)createControls:(NSArray<NSDictionary*>*)shortcuts
{
	_motion = [[CMMotionManager alloc] init];
	_base = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 2 * StickRadius, 2 * StickRadius)];
	_knob = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 42, 42)];
	for (UIView* circle in @[_base, _knob])
	{
		circle.userInteractionEnabled = NO;
		circle.layer.cornerRadius = circle.bounds.size.width / 2;
		circle.layer.borderWidth = 1;
		circle.layer.borderColor = [UIColor.whiteColor colorWithAlphaComponent:.45].CGColor;
		circle.hidden = YES;
		[self addSubview:circle];
	}
	_base.backgroundColor = [UIColor.blackColor colorWithAlphaComponent:.2];
	_knob.backgroundColor = [UIColor.whiteColor colorWithAlphaComponent:.35];
	_buttons = [NSMutableArray new];
	[self addButton:Fire symbol:@"dot.scope" label:@"Fire"];
	[self addButton:Aim symbol:@"scope" label:@"Aim"];
	[self addButton:' ' symbol:@"arrow.up" label:@"Jump"];
	[self addButton:'R' symbol:@"arrow.clockwise" label:@"Reload"];
	UIButton* swap = [self addButton:'Q' symbol:@"arrow.left.arrow.right" label:@"Swap weapon"];
	if (shortcuts.count > 0)
	{
		NSMutableArray<UIAction*>* choices = [NSMutableArray arrayWithCapacity:shortcuts.count];
		for (NSDictionary* binding in shortcuts)
		{
			[choices addObject:Shortcut(binding)];
		}
		swap.menu = [UIMenu menuWithChildren:choices];
	}
	[self addButton:'E' symbol:@"hand.raised.fill" label:@"Interact"];
	[self addButton:'G' symbol:@"burst.fill" label:@"Grenade"];
	[self addButton:27 symbol:@"pause.fill" label:@"Pause"];
}

- (UIButton*)addButton:(NSInteger)code symbol:(NSString*)symbol label:(NSString*)label
{
	UIButton* button = [UIButton buttonWithType:UIButtonTypeCustom];
	const CGFloat d = code == Fire ? 72 : 48;
	button.frame = CGRectMake(0, 0, d, d);
	button.tag = code;
	button.accessibilityLabel = ControlLabel(label);
	button.layer.cornerRadius = d / 2;
	button.layer.borderWidth = 1;
	button.layer.borderColor = [UIColor.whiteColor colorWithAlphaComponent:.36].CGColor;
	button.tintColor = [UIColor.whiteColor colorWithAlphaComponent:.85];
	button.backgroundColor = [UIColor.blackColor colorWithAlphaComponent:.3];
	button.hidden = YES;
	[button setImage:[UIImage systemImageNamed:symbol] forState:UIControlStateNormal];
	if (code == 'Q')
	{
		[button addAction:[UIAction actionWithHandler:^(UIAction*) {
			Tap('Q');
		}] forControlEvents:UIControlEventPrimaryActionTriggered];
	}
	else
	{
		[button addTarget:self action:@selector(press:) forControlEvents:UIControlEventTouchDown];
		[button addTarget:self action:@selector(releaseButton:) forControlEvents:
			UIControlEventTouchUpInside | UIControlEventTouchUpOutside | UIControlEventTouchCancel];
		if (code == Fire || code == Aim)
		{
			[button addTarget:self action:@selector(trackAim:event:) forControlEvents:
				UIControlEventTouchDragInside | UIControlEventTouchDragOutside];
		}
	}
	[_buttons addObject:button];
	[self addSubview:button];
	return button;
}

- (void)trackAim:(UIButton*)button event:(UIEvent*)event
{
	UITouch* touch = [event touchesForView:button].anyObject;
	if (!touch)
	{
		return;
	}
	if (button.tag == Aim && !_aimDragging && _motionStream)
	{
		// Small shifts of the thumb holding the sight button should not
		// overpower a fine wrist correction. Deliberate drags still work.
		const auto current = [touch locationInView:self];
		const auto previous = [touch previousLocationInView:self];
		_aimTravel.x += current.x - previous.x;
		_aimTravel.y += current.y - previous.y;
		const CGFloat movement = hypot(_aimTravel.x, _aimTravel.y);
		constexpr CGFloat slop = 3.5;
		if (movement > slop)
		{
			_aimDragging = YES;
			const CGFloat drag = 2 * (movement - slop) / movement;
			IOS::AddLookDelta(_aimTravel.x * drag, _aimTravel.y * drag);
		}
	}
	else
	{
		Look(touch, self);
	}
}

- (void)button:(UIButton*)button pressed:(BOOL)pressed
{
	if (button.selected == pressed)
	{
		return;
	}
	button.selected = pressed;
	if (button.tag == Aim)
	{
		_aimTravel = CGPointZero;
		_aimDragging = NO;
	}
	if (button.tag >= Fire)
	{
		const CGSize pixels = ((CAMetalLayer*)self.layer).drawableSize;
		Pointer(CGPointMake(pixels.width / 2, pixels.height / 2), int(button.tag - Fire), pressed);
	}
	else
	{
		Key(uint32_t(button.tag), pressed);
	}
}

- (void)press:(UIButton*)button
{
	[self button:button pressed:YES];
}

- (void)releaseButton:(UIButton*)button
{
	[self button:button pressed:NO];
}

- (void)refreshMotion:(BOOL)captured
{
	uint64_t stream = 0;
	if (_captureTimer)
	{
		const auto orientation = self.window.windowScene.effectiveGeometry.interfaceOrientation;
		if (UIInterfaceOrientationIsLandscape(orientation))
		{
			stream = IOS::Motion.Stream(orientation == UIInterfaceOrientationLandscapeLeft, captured);
		}
	}
	if (_motionStream == stream)
	{
		return;
	}
	if (_motionStream)
	{
		[_motion stopDeviceMotionUpdates];
	}
	_motionStream = stream;
	if (!stream)
	{
		return;
	}
	if (!_motionQueue)
	{
		_motionQueue = [[NSOperationQueue alloc] init];
		_motionQueue.name = @"Sailor Device Motion";
		_motionQueue.maxConcurrentOperationCount = 1;
		_motionQueue.qualityOfService = NSQualityOfServiceUserInteractive;
	}
	_motion.deviceMotionUpdateInterval = 1.0 / 120.0;
	[_motion startDeviceMotionUpdatesUsingReferenceFrame:CMAttitudeReferenceFrameXArbitraryZVertical
		toQueue:_motionQueue withHandler:^(CMDeviceMotion* sample, NSError* error) {
			if (sample && !error)
			{
				const auto rate = sample.rotationRate;
				const auto gravity = sample.gravity;
				IOS::Motion.Sample(stream, sample.timestamp,
					glm::vec3(rate.x, rate.y, rate.z), glm::vec3(gravity.x, gravity.y, gravity.z));
			}
			else if ([error.domain isEqualToString:CMErrorDomain] &&
				(error.code == CMErrorNotAvailable || error.code == CMErrorNotAuthorized || error.code == CMErrorNotEntitled))
			{
				IOS::Motion.SetAvailable(false, stream);
			}
		}];
}

- (void)refreshControls
{
	const BOOL captured = _buttons && IOS::IsLookCaptured();
	[self refreshMotion:captured];
	if (captured == _captured)
	{
		return;
	}
	_captured = captured;
	if (_pointer)
	{
		Pointer([self pixel:_pointer], 0, false);
		_pointer = nil;
	}
	_look = _movement = nil;
	[self moveStick:_base.center];
	_base.hidden = _knob.hidden = !captured;
	for (UIButton* button in _buttons)
	{
		[self releaseButton:button];
		button.hidden = !captured;
	}
}

- (void)moveStick:(CGPoint)point
{
	const CGFloat x = (point.x - _base.center.x) / StickRadius;
	const CGFloat y = (point.y - _base.center.y) / StickRadius;
	const CGFloat radius = MAX(1.0, hypot(x, y));
	_knob.center = CGPointMake(_base.center.x + x * StickRadius / radius, _base.center.y + y * StickRadius / radius);
	const bool down[] = { y < -.23, x < -.36, y > .23, x > .36, y < -1.05 };
	for (size_t i = 0; i < std::size(Movement); ++i)
	{
		if (_held[i] != down[i])
		{
			_held[i] = down[i];
			Key(Movement[i], down[i]);
		}
	}
}

- (CGPoint)pixel:(UITouch*)touch
{
	const CGPoint p = [touch locationInView:self];
	const CGSize pixels = ((CAMetalLayer*)self.layer).drawableSize;
	return CGPointMake(p.x * pixels.width / self.bounds.size.width, p.y * pixels.height / self.bounds.size.height);
}

- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event
{
	[self refreshControls];
	for (UITouch* touch in touches)
	{
		const CGPoint p = [touch locationInView:self];
		if (!_captured)
		{
			if (!_pointer)
			{
				_pointer = touch;
				Pointer([self pixel:touch], 0, true);
			}
		}
		else if (!_movement && p.x < self.bounds.size.width * .4)
		{
			_movement = touch;
			[self moveStick:p];
		}
		else if (!_look)
		{
			_look = touch;
		}
	}
}

- (void)touchesMoved:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event
{
	for (UITouch* touch in touches)
	{
		const CGPoint p = [touch locationInView:self];
		if (touch == _movement)
		{
			[self moveStick:p];
		}
		else if (touch == _look)
		{
			Look(touch, self);
		}
		else if (touch == _pointer)
		{
			Pointer([self pixel:touch], -1, false);
		}
	}
}

- (void)touchesEnded:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event
{
	for (UITouch* touch in touches)
	{
		if (touch == _movement)
		{
			_movement = nil;
			[self moveStick:_base.center];
		}
		else if (touch == _look)
		{
			_look = nil;
		}
		else if (touch == _pointer)
		{
			_pointer = nil;
			Pointer([self pixel:touch], 0, false);
		}
	}
}

- (void)touchesCancelled:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event
{
	// An interrupted menu gesture must not become a tap when the finger lifts.
	if (_pointer && [touches containsObject:_pointer])
	{
		_pointer = nil;
		IOS::EnqueueInput(Event{ Event::Type::Reset });
	}
	[self touchesEnded:touches withEvent:event];
}
@end
