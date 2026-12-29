#pragma once

#if defined(SAILOR_WEBGPU)
#include "Platform/Web/Window.h"
#elif defined(SAILOR_IOS)
#include "Platform/iOS/Window.h"
#elif defined(__APPLE__)
#include "Platform/Mac/Window.h"
#elif defined(__linux__)
#include "Platform/Linux/Window.h"
#else
#include "Platform/Win32/Window.h"
#endif

namespace Sailor::Platform
{
#if defined(SAILOR_WEBGPU)
	using NativeWindow = Web::Window;
#elif defined(SAILOR_IOS)
	using NativeWindow = IOS::Window;
#elif defined(__APPLE__)
	using NativeWindow = Mac::Window;
#elif defined(__linux__)
	using NativeWindow = Linux::Window;
#else
	using NativeWindow = Win32::Window;
#endif
}
