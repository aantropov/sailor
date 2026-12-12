#pragma once

#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)
#include "Containers/List.h"

namespace Sailor
{
	// The browser event loop and Jolt run on the same thread.
	template<typename T>
	class TDispatchQueue
	{
	public:
		void push(T value)
		{
			m_queue.PushBack(std::move(value));
		}

		bool try_pop(T& value)
		{
			if (m_queue.IsEmpty())
			{
				return false;
			}
			value = std::move(*m_queue.First());
			m_queue.PopFront();
			return true;
		}

	private:
		TList<T> m_queue;
	};
}
#else
#if __has_include(<concurrent_queue.h>)
#include <concurrent_queue.h>
#else
#include <tbb/concurrent_queue.h>
namespace concurrency = tbb;
#endif

namespace Sailor
{
	template<typename T>
	using TDispatchQueue = concurrency::concurrent_queue<T>;
}
#endif
