#include "Platform/Win32/Input.h"
#if defined(__APPLE__)
#include "Platform/iOS/Window.h"
#include "Platform/iOS/Motion.h"
#endif

#include <atomic>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

using namespace Sailor;
using namespace Sailor::Win32;
using Sailor::Platform::InputEvent;
using Type = InputEvent::Type;

namespace
{
	void Require(bool condition, std::string_view message)
	{
		if (!condition) throw std::runtime_error(std::string(message));
	}

#if defined(__APPLE__)
	void TestIPhoneMotion()
	{
		IOS::MotionInput motion;
		motion.Request(true);
		Require(!motion.Stream(true), "An unavailable motion sensor cannot start");
		motion.SetAvailable(true);
		Require(!motion.Stream(true), "Motion input must start disabled");
		motion.Request(true);
		const auto left = motion.Stream(true);
		const glm::vec3 upright(1.f, 0.f, 0.f);
		const glm::vec3 rate(.5f, -.25f, 0.f);
		motion.Sample(left, 1., rate, upright);
		motion.Sample(left, 1.01, rate, upright);
		motion.Sample(left, 1.01, -rate, upright);
		motion.Sample(left, 1.03, rate, upright);
		auto expected = glm::vec2(.015f, -.0075f);
		Require(glm::length(motion.Consume() - expected) < 1.e-6f && motion.Consume() == glm::vec2(0),
			"Integrate actual sample times once and ignore duplicate timestamps");
		motion.Sample(left, 1.04, rate, upright);
		const auto right = motion.Stream(false);
		motion.SetAvailable(false, left);
		Require(motion.IsAvailable() && right == motion.Stream(false), "Stale motion errors cannot stop the current stream");
		motion.Sample(left, 1.08, rate, upright);
		motion.Sample(right, 1.05, -rate, -upright);
		motion.Sample(right, 1.08, -rate, -upright);
		Require(glm::length(motion.Consume() - expected) < 1.e-6f,
			"Flipping the screen must preserve aiming direction and invalidate old callbacks");
		motion.Sample(right, 2., glm::vec3(0, 0, -.5f), glm::vec3(0, 0, -1));
		motion.Sample(right, 2.02, glm::vec3(0, 0, -.5f), glm::vec3(0, 0, -1));
		Require(glm::length(motion.Consume() - glm::vec2(.01f, 0.f)) < 1.e-6f,
			"Yaw must follow gravity when the screen faces up, without integrating the gap");
		motion.Sample(right, 3., glm::vec3(.002f), upright);
		motion.Sample(right, 3.02, glm::vec3(.002f), upright);
		Require(motion.Consume() == glm::vec2(0), "Stationary sensor noise must not drift");
		motion.Sample(right, 3.03, rate, upright);
		motion.Request(false);
		motion.Sample(right, 3.04, rate, upright);
		Require(!motion.Stream(false) && motion.Consume() == glm::vec2(0), "Disabling clears pending rotations");
		for (int fps : { 30, 60, 120 })
		{
			motion.Request(true);
			const auto stream = motion.Stream(true);
			glm::vec2 turn(0.f);
			int sample = 0;
			for (int frame = 1; frame <= fps; ++frame)
			{
				while (sample * fps <= frame * 100)
				{
					motion.Sample(stream, .01 * sample, rate, upright);
					++sample;
				}
				turn += motion.Consume();
			}
			Require(glm::length(turn - glm::vec2(rate)) < 1.e-6f, "A one second turn must be independent of frame rate");
			motion.Request(false);
		}
		motion.Request(true);
		const auto resumed = motion.Stream(true);
		for (int i = 0; i <= 20; ++i)
		{
			motion.Sample(resumed, i * .01, rate, upright);
		}
		const auto afterStall = motion.Consume();
		Require(afterStall.x > 0 && afterStall.x <= .06f, "A stalled frame must not replay a long turn");
		motion.Sample(resumed, .21, rate, upright);
		motion.SetAvailable(false, resumed);
		Require(!motion.Stream(true) && motion.Consume() == glm::vec2(0), "Sensor loss must discard pending angles");
		motion.SetAvailable(true);
		motion.Request(true);
		Require(motion.Stream(true) != resumed && motion.Consume() == glm::vec2(0), "Reactivation starts a new stream");
	}

	void TestLandscapeAiming()
	{
		using Motion = IOS::MotionInput;
		for (const bool left : { false, true })
		{
			const float sign = left ? 1.f : -1.f;
			const auto measure = [left](glm::vec3 rate, glm::vec3 gravity, Motion::Space space = Motion::Space::Player)
			{
				Motion sensor;
				sensor.SetAvailable(true);
				sensor.Request(true, space);
				const auto stream = sensor.Stream(left);
				sensor.Sample(stream, 1., rate, gravity);
				sensor.Sample(stream, 1.02, rate, gravity);
				return sensor.Consume(1.02);
			};
			const glm::vec3 down(sign, 0, 0), right(0, sign, 0), clockwise(0, 0, -1);
			for (const float tilt : { 0.f, 30.f, 60.f, 90.f })
			{
				for (const float bank : { -25.f, 0.f, 25.f })
				{
					// Gravity and the horizontal hinge are orthogonal in a banked grip.
					const float a = glm::radians(tilt), b = glm::radians(bank);
					const auto vertical = down * std::cos(a) + clockwise * std::sin(a);
					const auto gravity = vertical * std::cos(b) + right * std::sin(b);
					const auto hinge = right * std::cos(b) - vertical * std::sin(b);
					const auto roll = clockwise * std::cos(a) - down * std::sin(a);
					for (const float speed : { -1.f, 1.f })
					{
						const float angle = speed * .02f;
						Require(glm::length(measure(gravity * speed, gravity) - glm::vec2(angle, 0)) < 1.e-6f,
							"A horizontal turn must not change camera pitch");
						Require(glm::length(measure(hinge * speed, gravity) - glm::vec2(0, angle)) < 1.e-6f,
							"Raising or lowering the phone must not turn the camera sideways");
						Require(glm::length(measure(roll * speed, gravity)) < 1.e-6f, "Ignore roll about the line of sight");
					}
				}
			}
			Require(glm::length(measure(down, right) - glm::vec2(.02f, 0)) < 1.e-6f,
				"A sideways grip must not collapse the aiming axes");
			Require(glm::length(measure(down - right, clockwise, Motion::Space::Screen) - glm::vec2(.02f, -.02f)) < 1.e-6f &&
				measure(clockwise, clockwise, Motion::Space::Screen) == glm::vec2(0), "Camera mode follows screen axes");
			Require(glm::length(measure(clockwise + right, down, Motion::Space::Wheel) - glm::vec2(.02f)) < 1.e-6f &&
				measure(down, down, Motion::Space::Wheel) == glm::vec2(0), "Wheel mode turns clockwise in both orientations");
		}

		Motion sensor;
		sensor.SetAvailable(true);
		sensor.Request(true, Motion::Space::Player, true);
		const auto preview = sensor.Stream(true, false);
		Require(preview && !sensor.Stream(true), "Preview requires an uncaptured menu");
		const glm::vec3 down(1, 0, 0);
		sensor.Sample(preview, 2., down, down);
		sensor.Sample(preview, 2.01, down, down);
		sensor.Request(true, Motion::Space::Screen, true);
		const auto switched = sensor.Stream(true, false);
		Require(switched && preview != switched && sensor.Consume(2.01) == glm::vec2(0), "Changing axes clears old samples");
		sensor.Sample(switched, 2.02, down, down);
		sensor.Sample(switched, 2.03, down, down);
		sensor.Request(true, Motion::Space::Screen);
		sensor.Sample(switched, 2.04, down, down);
		Require(!sensor.Stream(true, false) && sensor.Stream(true) != switched && sensor.Consume(2.04) == glm::vec2(0),
			"Preview cannot steer gameplay after closing the menu");
	}

	void TestMotionFrameTiming()
	{
		for (const int fps : { 30, 60, 120 })
		{
			IOS::MotionInput sensor;
			sensor.SetAvailable(true);
			sensor.Request(true);
			const auto stream = sensor.Stream(true);
			const glm::vec3 down(1, 0, 0), rate(1, -.5f, 0);
			sensor.Sample(stream, .99, rate, down);
			sensor.Sample(stream, 1., rate, down);
			sensor.Consume(1.);
			int sample = 0;
			for (int frame = 1; frame <= fps; ++frame)
			{
				while ((sample + 1) * fps <= frame * 100)
				{
					++sample;
					sensor.Sample(stream, 1. + .01 * sample, rate, down);
				}
				const auto step = sensor.Consume(1. + double(frame) / fps);
				Require(glm::length(step - glm::vec2(rate) / float(fps)) < 1.e-6f,
					"A 100 Hz sensor should give uniform camera steps across frame rates");
			}
			const auto lead = sensor.Consume(2.008);
			sensor.Sample(stream, 2.01, -rate, down);
			Require(glm::length(lead + sensor.Consume(2.01)) < 1.e-6f, "Reversing direction must cancel any prediction");
			const auto tail = sensor.Consume(2.06);
			Require(glm::length(tail) <= .012f && sensor.Consume(2.09) == glm::vec2(0),
				"A sensor outage must not extrapolate more than one sample or pull the aim back");
		}
	}

	void TestIPhoneInput()
	{
		GlobalInput::Reset();
		IOS::Window window;
		int layer{};
		IOS::AttachSurface(&layer, 1280, 590);
		IOS::SetForeground(true);
		window.SetRunning(true);
		window.SetActive(true);
		window.RequestMouseCapture(true);
		Require(window.IsActive() && window.GetCenterPointClient() == glm::ivec2(640, 295),
			"The iPhone viewport must use drawable pixels");
		const auto before = GlobalInput::GetInputState();
		std::jthread touch([]
		{
			IOS::EnqueueInput({ Type::Key, 0, 0, 'W', -1, true });
			IOS::EnqueueInput({ Type::MouseButton, 42, 87, 0, 0, true });
			IOS::EnqueueInput({ Type::MouseButton, 44, 91, 0, 0, false });
			IOS::AddLookDelta(3, -1);
			IOS::AddLookDelta(4, -2);
		});
		touch.join();
		IOS::BeginInputFrame();
		auto pressed = GlobalInput::GetInputState();
		pressed.TrackForChanges(before);
		Require(pressed.IsKeyPressed('W') && pressed.IsButtonClick(VK_LBUTTON) &&
			pressed.GetButtonPressCursorPos(VK_LBUTTON) == glm::ivec2(42, 87),
			"A tap between frames must keep its press position while moving");
		Require(window.ConsumeMouseDelta() == glm::vec2(7, -3) && window.ConsumeMouseDelta() == glm::vec2(0),
			"Look motion must accumulate and be consumed once");
		IOS::BeginInputFrame();
		const auto released = GlobalInput::GetInputState();
		Require(!released.IsButtonDown(VK_LBUTTON) && released.IsKeyDown('W'),
			"Releasing fire must preserve the stick");
		IOS::AddLookDelta(8, 2);
		IOS::Motion.SetAvailable(true);
		IOS::Motion.Request(true);
		Require(IOS::Motion.Stream(true) != 0, "Motion can start during gameplay");
		window.RequestMouseCapture(false);
		Require(!IOS::Motion.Stream(true), "Menus stop motion input");
		window.RequestMouseCapture(true);
		IOS::Motion.Request(true);
		IOS::SetForeground(false);
		Require(!IOS::Motion.Stream(true), "Background scenes must stop motion input");
		IOS::EnqueueInput({ Type::Key, 0, 0, 'A', -1, true });
		Require(window.IsIconic() && !window.IsActive(), "Background scenes must suspend gameplay");
		IOS::SetForeground(true);
		IOS::BeginInputFrame();
		Require(!GlobalInput::GetInputState().IsKeyDown('W') && !GlobalInput::GetInputState().IsKeyDown('A') &&
			window.ConsumeMouseDelta() == glm::vec2(0), "Resuming must discard stale touches");
		IOS::RequestClose();
		window.ProcessSystemMessages();
		Require(!window.IsRunning(), "Disconnecting the iPhone scene must stop the engine loop");
		window.Destroy();
		IOS::AttachSurface(nullptr, 0, 0);
	}
#endif

	void TestOwnedDelivery()
	{
		GlobalInput::ProcessPendingEvents(false);
		GlobalInput::Reset();
		std::jthread native([]
		{
			GlobalInput::QueueNativeEvent({ Type::MouseButton, -23.0f, 71.0f, 0, 0, true });
			GlobalInput::QueueNativeEvent({ Type::Key, 0.0f, 0.0f, 'W', -1, true });
			GlobalInput::QueueNativeEvent({ Type::MouseWheel, 0.5f, 2.5f });
		});
		native.join();
		const auto previous = GlobalInput::GetInputState();
		Require(!previous.IsKeyDown('W') && !previous.IsButtonDown(VK_LBUTTON) && previous.GetCursorPos() == glm::ivec2{},
			"native producers must not publish mutable input before the frame-owner drain");
		GlobalInput::ProcessPendingEvents(true);
		auto current = GlobalInput::GetInputState();
		current.TrackForChanges(previous);
		Require(current.IsKeyPressed('W') && current.IsButtonClick(VK_LBUTTON), "the owner must receive key and button presses");
		Require(current.GetCursorPos() == glm::ivec2(-23, 71) && current.GetButtonPressCursorPos(VK_LBUTTON) == glm::ivec2(-23, 71),
			"a click without a preceding move must carry its signed client coordinates");
		Require(current.GetMouseWheelDelta() == 2.5f, "normalized wheel input must reach the gameplay frame");
		GlobalInput::ProcessPendingEvents(true);
		auto next = GlobalInput::GetInputState();
		next.TrackForChanges(current);
		Require(next.IsKeyDown('W') && !next.IsKeyPressed('W') && next.GetMouseWheelDelta() == 0.0f,
			"an empty drain must not replay events or synthesize a new press");

		GlobalInput::QueueNativeEvent({ Type::Focus });
		GlobalInput::ProcessPendingEvents(true);
		auto released = GlobalInput::GetInputState();
		released.TrackForChanges(next);
		Require(!released.IsKeyDown('W') && !released.IsButtonDown(VK_LBUTTON) &&
			released.GetButtonPressCursorPos(VK_LBUTTON) == glm::ivec2{}, "focus loss must release keys, buttons and press origins");
		Require(released.GetCursorPos() == next.GetCursorPos() && released.GetMouseWheelDelta() == 0.0f,
			"focus loss must not turn reset coordinate origins into artificial movement or scrolling");
		GlobalInput::QueueNativeEvent({ Type::Focus, 0.0f, 0.0f, 0, -1, true });
		GlobalInput::ProcessPendingEvents(true);
		Require(!GlobalInput::GetInputState().IsKeyDown('W'), "focus gain must not restore a key released outside the window");
	}

	void TestPhysicalModifiers()
	{
		struct Keys { uint32_t aggregate; uint32_t left; uint32_t right; };
		for (const auto keys : { Keys{ VK_SHIFT, VK_LSHIFT, VK_RSHIFT },
			Keys{ VK_CONTROL, VK_LCONTROL, VK_RCONTROL }, Keys{ VK_MENU, VK_LMENU, VK_RMENU } })
		{
			GlobalInput::Reset();
			GlobalInput::ApplyEvent({ Type::Key, 0.0f, 0.0f, keys.left, -1, true });
			Require(GlobalInput::GetInputState().IsKeyDown(keys.left) && GlobalInput::GetInputState().IsKeyDown(keys.aggregate),
				"a physical modifier press must retain its identity and set the aggregate modifier");
			const auto first = GlobalInput::GetInputState();
			GlobalInput::ApplyEvent({ Type::Key, 0.0f, 0.0f, keys.right, -1, true });
			GlobalInput::ApplyEvent({ Type::Key, 0.0f, 0.0f, keys.left, -1, false });
			Require(!GlobalInput::GetInputState().IsKeyDown(keys.left) && GlobalInput::GetInputState().IsKeyDown(keys.right) &&
				GlobalInput::GetInputState().IsKeyDown(keys.aggregate), "releasing one side must not release its held sibling");
			auto held = GlobalInput::GetInputState();
			held.TrackForChanges(first);
			Require(!held.IsKeyPressed(keys.aggregate) && held.IsKeyPressed(keys.right),
				"a second physical press must not restart the held aggregate in the next frame");
			GlobalInput::ApplyEvent({ Type::Key, 0.0f, 0.0f, keys.right, -1, false });
			Require(!GlobalInput::GetInputState().IsKeyDown(keys.aggregate), "the aggregate must release with the last physical key");
			GlobalInput::ApplyEvent({ Type::Key, 0.0f, 0.0f, keys.aggregate, -1, true });
			Require(GlobalInput::GetInputState().IsKeyDown(keys.aggregate), "generic remote modifiers must remain supported");
			GlobalInput::ApplyEvent({ Type::Focus });
			GlobalInput::ApplyEvent({ Type::Key, 0.0f, 0.0f, keys.left, -1, true });
			GlobalInput::ApplyEvent({ Type::Key, 0.0f, 0.0f, keys.right, -1, true });
			GlobalInput::ApplyEvent({ Type::Focus });
			Require(!GlobalInput::GetInputState().IsKeyDown(keys.aggregate) && !GlobalInput::GetInputState().IsKeyDown(keys.left) &&
				!GlobalInput::GetInputState().IsKeyDown(keys.right),
				"focus loss must clear both physical and aggregate modifiers");
		}
	}

	void TestHiddenNativeInputIsDiscarded()
	{
		GlobalInput::Reset();
		GlobalInput::ApplyEvent({ Type::Key, 0.0f, 0.0f, 'A', -1, true });
		GlobalInput::QueueNativeEvent({ Type::Focus });
		GlobalInput::QueueNativeEvent({ Type::Key, 0.0f, 0.0f, 'W', -1, true });
		GlobalInput::ProcessPendingEvents(false);
		GlobalInput::ProcessPendingEvents(true);
		Require(GlobalInput::GetInputState().IsKeyDown('A') && !GlobalInput::GetInputState().IsKeyDown('W'),
			"discarded hidden-window callbacks must neither reset remote input nor survive into the next session");
	}

	void TestConcurrentProducers()
	{
		GlobalInput::Reset();
		const auto previous = GlobalInput::GetInputState();
		std::atomic<uint32_t> completed{ 0 };
		std::jthread producers[4];
		for (uint32_t thread = 0; thread < 4; ++thread)
		{
			producers[thread] = std::jthread([&, thread]
			{
				for (uint32_t i = 0; i < 2000; ++i)
				{
					GlobalInput::QueueNativeEvent({ Type::Key, 0.0f, 0.0f, 'A' + thread, -1, (i % 2) == 0 });
					GlobalInput::QueueNativeEvent({ Type::MouseWheel, 0.0f, 1.0f });
				}
				completed.fetch_add(1, std::memory_order_release);
			});
		}
		while (completed.load(std::memory_order_acquire) != 4)
		{
			GlobalInput::ProcessPendingEvents(true);
			std::this_thread::yield();
		}
		for (auto& producer : producers) producer.join();
		GlobalInput::ProcessPendingEvents(true);
		auto current = GlobalInput::GetInputState();
		current.TrackForChanges(previous);
		Require(current.GetMouseWheelDelta() == 8000.0f, "concurrent producers must deliver every wheel event exactly once");
		for (uint32_t key = 'A'; key <= 'D'; ++key)
			Require(!current.IsKeyDown(key), "each producer's final release must follow its press");
	}
}

int main()
{
	try
	{
		TestOwnedDelivery();
		TestPhysicalModifiers();
		TestHiddenNativeInputIsDiscarded();
		TestConcurrentProducers();
#if defined(__APPLE__)
		TestIPhoneMotion();
		TestLandscapeAiming();
		TestMotionFrameTiming();
		TestIPhoneInput();
#endif
		std::cout << "Input owner: queued delivery, focus, coordinates, wheel, source selection and concurrent producers passed\n";
		return 0;
	}
	catch (const std::exception& error)
	{
		std::cerr << error.what() << '\n';
		return 1;
	}
}
