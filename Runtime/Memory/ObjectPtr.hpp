#pragma once
#include <cassert>
#include <type_traits>
#include "Core/Defines.h"
#include "SharedPtr.hpp"
#include "ObjectAllocator.hpp"
#include "Core/YamlSerializable.h"

#if defined(_MSC_VER)
# pragma warning(push)
# pragma warning(disable: 4251)
#endif

namespace Sailor
{
	class Object;

	// The idea under TObjectPtr is proper handling of game objects with fuzzy ownership
	// Any exampler of TObjectPtr is
	// 1. Able to Destroy object
	// 2. Able to check that object is destroyed
	// 3. To create the object you must specify ObjectAllocator
	// 4. To delete the object you should specify ObjectAllocator
	// That allows to write safe game related code and destroy the objects 
	// from the proper ownership, like World destroys GameObject, GameObject destroy Component
	// and all TObjectPtr pointers to destroyed objects aren't become dangling

	class SAILOR_SHARED_API TObjectPtrBase : public IYamlSerializable
	{
	protected:

		Object* m_pRawPtr = nullptr;
		TSmartPtrControlBlock* m_pControlBlock = nullptr;
		Memory::ObjectAllocatorPtr m_pAllocator = nullptr;

	public:

		virtual YAML::Node Serialize() const override;

		virtual void Deserialize(const YAML::Node& inData) override
		{
			check(0);
		}

		bool IsValid() const noexcept;

		bool IsInited() const noexcept { return m_pRawPtr != nullptr || m_pControlBlock != nullptr; }

		// Only if you know what you're doing
		void ForcelyDestroyObject();
	};

#if defined(_MSC_VER)
# pragma warning(pop)
#endif

	template<typename T>
	class TObjectPtr final : public TObjectPtrBase
	{
		//static_assert(std::is_base_of<Object, T>::value, "T must inherit from Object");

	public:

		template<typename... TArgs>
		static TObjectPtr<T> Make(Memory::ObjectAllocatorPtr pAllocator, TArgs&&... args) noexcept
		{
			void* ptr = pAllocator->Allocate(sizeof(T), alignof(T));
			auto pRes = TObjectPtr<T>(new (ptr) T(std::forward<TArgs>(args)...), pAllocator);

			return pRes;
		}

		TObjectPtr() noexcept = default;

		// Raw pointers
		SAILOR_API TObjectPtr(T* pRawPtr, Memory::ObjectAllocatorPtr pAllocator) noexcept
		{
			if (!pRawPtr || !pAllocator)
			{
				return;
			}

			m_pAllocator = std::move(pAllocator);
			check(m_pAllocator);
			AssignRawPtr(pRawPtr, nullptr);

			// We're storing object
			m_pControlBlock->m_sharedPtrCounter = 1;
		}

		// Basic copy/assignment
		SAILOR_API TObjectPtr(const TObjectPtr& pObjectPtr) noexcept
		{
			m_pAllocator = pObjectPtr.m_pAllocator;
			AssignRawPtr(pObjectPtr.m_pRawPtr, pObjectPtr.m_pControlBlock);
		}

		// Basic copy/assignment
		SAILOR_API TObjectPtr& operator=(const TObjectPtr& pObjectPtr) noexcept
		{
			TObjectPtr copy(pObjectPtr);
			Swap(std::move(copy));
			return *this;
		}

		SAILOR_API TObjectPtr(TObjectPtr&& pPtr) noexcept
		{
			Swap(std::move(pPtr));
		}

		SAILOR_API TObjectPtr& operator=(TObjectPtr&& pPtr) noexcept
		{
			Swap(std::move(pPtr));
			return *this;
		}

		// We support this operator to properly write next code TObjectPtr<T> p = nullptr;
		SAILOR_API TObjectPtr& operator=(T* pRaw) noexcept
		{
			check(!pRaw);
			Clear();
			return *this;
		}

		template<typename R>
		TObjectPtr(const TObjectPtr<R>& pDerivedPtr) noexcept requires IsBaseOf<T, R>
		{
			m_pAllocator = pDerivedPtr.m_pAllocator;
			AssignRawPtr(static_cast<T*>(pDerivedPtr.m_pRawPtr), pDerivedPtr.m_pControlBlock);
		}

		template<typename R>
		TObjectPtr(TObjectPtr<R>&& pDerivedPtr) noexcept requires IsBaseOf<T, R>
		{
			Swap(std::move(pDerivedPtr));
		}

		template<typename R>
		TObjectPtr& operator=(TObjectPtr<R> pDerivedPtr) noexcept  requires IsBaseOf<T, R>
		{
			Swap(std::move(pDerivedPtr));
			return *this;
		}

		SAILOR_API T* GetRawPtr() const noexcept
		{
			check(m_pControlBlock != nullptr && m_pControlBlock->m_sharedPtrCounter > 0);
			return static_cast<T*>(m_pRawPtr);
		}

		template<typename R>
		SAILOR_API __forceinline TObjectPtr<R> StaticCast()
		{
			if (R* pRes = static_cast<R*>(m_pRawPtr))
			{
				TObjectPtr<R> ptr;
				ptr.m_pAllocator = m_pAllocator;
				ptr.AssignRawPtr(pRes, m_pControlBlock);

				return ptr;
			}
			return TObjectPtr<R>();
		}

		template<typename R>
		SAILOR_API __forceinline TObjectPtr<R> DynamicCast() requires IsBaseOf<Object, R>
		{
			if (R* pRes = dynamic_cast<R*>(m_pRawPtr))
			{
				TObjectPtr<R> ptr;
				ptr.m_pAllocator = m_pAllocator;
				ptr.AssignRawPtr(pRes, m_pControlBlock);

				return ptr;
			}
			return TObjectPtr<R>();
		}

		template<typename R>
		SAILOR_API __forceinline TObjectPtr<const R> DynamicCast() const requires IsBaseOf<Object, R>
		{
			if (const R* pRes = dynamic_cast<const R*>(m_pRawPtr))
			{
				TObjectPtr<const R> ptr;
				ptr.m_pAllocator = m_pAllocator;
				ptr.AssignRawPtr(const_cast<R*>(pRes), const_cast<TSmartPtrControlBlock*>(m_pControlBlock));

				return ptr;
			}
			return TObjectPtr<const R>();
		}

		SAILOR_API T* operator->()  noexcept
		{
			check(m_pControlBlock != nullptr && m_pControlBlock->m_sharedPtrCounter > 0);
			return static_cast<T*>(m_pRawPtr);
		}

		SAILOR_API const T* operator->() const
		{
			check(m_pControlBlock != nullptr && m_pControlBlock->m_sharedPtrCounter > 0);
			return static_cast<T*>(m_pRawPtr);
		}

		SAILOR_API T& operator*() noexcept
		{
			check(m_pControlBlock != nullptr && m_pControlBlock->m_sharedPtrCounter > 0);
			return *static_cast<T*>(m_pRawPtr);
		}

		SAILOR_API const T& operator*() const
		{
			check(m_pControlBlock != nullptr && m_pControlBlock->m_sharedPtrCounter > 0);
			return *static_cast<T*>(m_pRawPtr);
		}

		SAILOR_API explicit operator bool() const noexcept
		{
			//Object ptr is not valid if object is not valid
			return m_pRawPtr != nullptr && m_pControlBlock->m_sharedPtrCounter > 0;
		}

		SAILOR_API bool operator==(const TObjectPtr<T>& pRhs) const
		{
			return m_pRawPtr == pRhs.m_pRawPtr;
		}

		SAILOR_API bool operator!=(const TObjectPtr<T>& pRhs) const
		{
			return m_pRawPtr != pRhs.m_pRawPtr;
		}

		SAILOR_API void Clear() noexcept
		{
			DecrementRefCounter();
			m_pRawPtr = nullptr;
			m_pControlBlock = nullptr;
			m_pAllocator.Clear();
		}

		// Includes this retained handle. The object allocator owns object lifetime;
		// cache eviction may release its handle only when no consumer retains one.
		uint32_t GetNumRetainedReferences() const noexcept
		{
			return m_pControlBlock ? m_pControlBlock->m_weakPtrCounter.load() : 0u;
		}

		SAILOR_API ~TObjectPtr()
		{
			DecrementRefCounter();
		}

		SAILOR_API size_t GetHash() const
		{
			// TODO: implement hash_combine
			std::hash<const void*> p;
			return p(m_pControlBlock);
		}

		// Only allocator handler could destroy the object by design
		SAILOR_API void DestroyObject(Memory::ObjectAllocatorPtr pAllocator)
		{
			if (*this)
			{
				check(pAllocator == m_pAllocator);
				ForcelyDestroyObject();
			}
		}

	protected:

	private:

		SAILOR_API void AssignRawPtr(Object* pRawPtr, TSmartPtrControlBlock* pControlBlock)
		{
			if (m_pRawPtr == pRawPtr && m_pControlBlock == pControlBlock)
			{
				return;
			}

			if (m_pControlBlock)
			{
				DecrementRefCounter();
			}

			m_pControlBlock = nullptr;
			m_pRawPtr = nullptr;

			if (pRawPtr || pControlBlock)
			{
				m_pControlBlock = pControlBlock ? pControlBlock : new (m_pAllocator->Allocate(sizeof(TSmartPtrControlBlock), alignof(TSmartPtrControlBlock))) TSmartPtrControlBlock();
				m_pRawPtr = pRawPtr;
				IncrementRefCounter();
			}
		}

		SAILOR_API void IncrementRefCounter()
		{
			m_pControlBlock->m_weakPtrCounter++;
		}

		SAILOR_API void DecrementRefCounter()
		{
			// If we destroy the last then we destroy object
			if (m_pControlBlock != nullptr && --m_pControlBlock->m_weakPtrCounter == 0)
			{
				if (m_pControlBlock->m_sharedPtrCounter > 0)
				{
					ForcelyDestroyObject();
				}

				check(m_pAllocator);

				m_pAllocator->Free(m_pControlBlock);
				m_pControlBlock = nullptr;
				m_pAllocator.Clear();
			}
		}

		template<typename R>
		void Swap(TObjectPtr<R>&& pPtr) requires IsBaseOf<T, R> || IsSame<T, R>
		{
			if (static_cast<const void*>(this) == static_cast<const void*>(&pPtr))
			{
				return;
			}

			Clear();

			m_pRawPtr = pPtr.m_pRawPtr;
			m_pControlBlock = pPtr.m_pControlBlock;
			m_pAllocator = std::move(pPtr.m_pAllocator);

			pPtr.m_pRawPtr = nullptr;
			pPtr.m_pControlBlock = nullptr;
		}

		template<typename>
		friend class TObjectPtr;
	};
}

namespace std
{
	template<typename T>
	struct hash<Sailor::TObjectPtr<T>>
	{
		SAILOR_API std::size_t operator()(const Sailor::TObjectPtr<T>& p) const
		{
			return p.GetHash();
		}
	};
}
