#pragma once
#include <utility>

#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)
#include "Containers/List.h"
#elif __has_include(<concurrent_queue.h>)
#include <concurrent_queue.h>
#else
#include <tbb/concurrent_queue.h>
#endif

namespace Sailor
{
	template<typename T>
	class TDispatchQueue final
	{
#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)
		// The browser event loop and Jolt run on the same thread.
		TList<T> m_queue;

	public:
		void Push(T value) { m_queue.PushBack(std::move(value)); }

		bool TryPop(T& value)
		{
			if (m_queue.IsEmpty())
			{
				return false;
			}
			value = std::move(*m_queue.First());
			m_queue.PopFront();
			return true;
		}

#else
#if __has_include(<concurrent_queue.h>)
		concurrency::concurrent_queue<T> m_queue;
#else
		tbb::concurrent_queue<T> m_queue;
#endif

	public:
		void Push(T value) { m_queue.push(std::move(value)); }
		bool TryPop(T& value) { return m_queue.try_pop(value); }
#endif
	};
}
