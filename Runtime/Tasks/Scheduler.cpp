#include "Scheduler.h"
#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread/qos.h>
#endif
#include <fcntl.h>
#include <algorithm>
#include <mutex>
#include <set>
#include <string>
#include "Platform/Thread.h"
#include "Core/StringHash.h"

#include "Tasks/Tasks.h"
#include "Memory/SharedPtr.hpp"

using namespace std;
using namespace Sailor;
using namespace Sailor::Tasks;

WorkerThread::WorkerThread(
	Scheduler& scheduler,
	StringHash threadName,
	EThreadType threadType,
	std::condition_variable& refresh,
	std::mutex& mutex,
	TVector<ITaskPtr>& pTasksQueue) :
	m_scheduler(scheduler),
	m_threadName(threadName),
	m_threadType(threadType),
	m_refresh(refresh),
	m_sharedQueueMutex(mutex),
	m_pSharedTaskQueue(pTasksQueue)
{
	m_pThread = TUniquePtr<std::thread>::Make(&WorkerThread::Process, this);
#if defined(_WIN32)
	HANDLE threadHandle = m_pThread->native_handle();
	m_threadId = ::GetThreadId(threadHandle);
#else
	m_threadId = (DWORD)std::hash<std::thread::id>{}(m_pThread->get_id());
#endif
}

WorkerThread::~WorkerThread()
{
}

void WorkerThread::Join()
{
	SAILOR_PROFILE_FUNCTION();
	m_pThread->join();
}

void WorkerThread::WaitIdle()
{
	SAILOR_PROFILE_FUNCTION();
	while (HasPendingTasks())
	{
		std::this_thread::yield();
	}
}

bool WorkerThread::HasPendingTasks() const
{
	if (m_bIsBusy.load())
	{
		return true;
	}

	const std::lock_guard<std::mutex> lock(m_queueMutex);
	return m_bIsBusy.load() || !m_pTaskQueue.IsEmpty();
}

void WorkerThread::ForcelyPushTask(const ITaskPtr& pTask)
{
	SAILOR_PROFILE_FUNCTION();
	{
		const std::lock_guard<std::mutex> lock(m_queueMutex);
		m_pTaskQueue.Add(pTask);
	}

	SetExecFlag();
	m_refresh.notify_all();
}

bool WorkerThread::TryFetchTask(ITaskPtr& pOutTask)
{
	SAILOR_PROFILE_FUNCTION();

	const std::lock_guard<std::mutex> lock(m_queueMutex);
	for (size_t i = m_pTaskQueue.Num(); i > 0; --i)
	{
		if (m_pTaskQueue[i - 1]->IsReadyToStart())
		{
			pOutTask = m_pTaskQueue[i - 1];
			m_pTaskQueue.RemoveAt(i - 1);
			m_bIsBusy = true;
			return true;
		}
	}
	return false;
}

void WorkerThread::ProcessTask(ITaskPtr& task)
{
	SAILOR_PROFILE_FUNCTION();

	if (task)
	{
		SAILOR_PROFILE_SCOPE("Task Execution");
		SAILOR_PROFILE_TEXT(task->GetName());

		m_bIsBusy = true;
		task->Execute();
		task.Clear();
		m_bIsBusy = false;
	}
}

void WorkerThread::SetExecFlag()
{
	std::unique_lock<std::mutex> lk(m_sharedQueueMutex);
	m_bExecFlag++;
}

void WorkerThread::Process()
{
	const auto& threadName = m_threadName.ToString();
	Sailor::Utils::SetThreadName(threadName);

	SAILOR_PROFILE_THREAD_NAME(threadName.c_str());

	if (m_threadType == EThreadType::Render || m_threadType == EThreadType::RHI || m_threadType == EThreadType::Present)
	{
#if defined(_WIN32)
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
#endif
	}
	else if (m_threadType == EThreadType::GI)
	{
#if defined(_WIN32)
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__APPLE__)
		pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
	}

	ITaskPtr pCurrentTask;
	while (!m_scheduler.m_bIsTerminating)
	{
		{
			std::unique_lock<std::mutex> lk(m_sharedQueueMutex);
			m_refresh.wait(lk, [this, &pCurrentTask]()
				{
					bool hasTask = false;
					if (m_bExecFlag > 0)
					{
						hasTask = TryFetchTask(pCurrentTask);

						if (!hasTask)
						{
							auto& queue = m_pSharedTaskQueue;
							const auto result = queue.FindIf(
								[&](const ITaskPtr& task)
								{
									return task->IsReadyToStart();
								});

							if (result != -1)
							{
								pCurrentTask = queue[result];
								queue.RemoveAt(result);
								hasTask = true;
							}
						}
					}

					const bool res = hasTask || (bool)m_scheduler.m_bIsTerminating;
					return res;
				});
			if (pCurrentTask)
			{
				m_bIsBusy = true;
			}

			if (m_bExecFlag > 0)
			{
				m_bExecFlag--;
			}
		}

		ProcessTask(pCurrentTask);
	}
}

void Scheduler::Initialize()
{
	AttachCurrentThreadAsMainThread();

#if defined(_WIN32)
	SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
#endif

	const unsigned coresCount = std::thread::hardware_concurrency();
	const unsigned numRHIThreads = RHIThreadsNum;
	constexpr unsigned MaxGIThreads = 16u;
	const unsigned numGIThreads = (std::max)(
		1u,
		(std::min)(MaxGIThreads, coresCount));
	const unsigned numReservedThreads = 9u + numRHIThreads;
	// Dedicated queues are often idle or throttled. Reserving all of their
	// threads must not prevent an eight-way gameplay batch from running.
	const unsigned minimumWorkers = (std::min)(8u, (std::max)(1u, coresCount));
	const unsigned numThreads = (std::max)(minimumWorkers,
		coresCount > numReservedThreads ? coresCount - numReservedThreads : 1u);

	WorkerThread* newRenderingThread = new WorkerThread(
		*this,
		"Render Thread"_h,
		EThreadType::Render,
		m_refreshCondVar[(uint32_t)EThreadType::Render],
		m_queueMutex[(uint32_t)EThreadType::Render],
		m_pSharedTaskQueue[(uint32_t)EThreadType::Render]);

	m_renderingThreadId = newRenderingThread->GetThreadId();
	m_threadTypes[m_renderingThreadId] = EThreadType::Render;
	m_workerThreads.Emplace(newRenderingThread);

	WorkerThread* newPresentThread = new WorkerThread(*this, "Present Thread"_h, EThreadType::Present,
		m_refreshCondVar[(uint32_t)EThreadType::Present],
		m_queueMutex[(uint32_t)EThreadType::Present],
		m_pSharedTaskQueue[(uint32_t)EThreadType::Present]);
	m_threadTypes[newPresentThread->GetThreadId()] = EThreadType::Present;
	m_workerThreads.Emplace(newPresentThread);

	for (uint32_t i = 0; i < numThreads; i++)
	{
		const auto threadName = StringHash::Runtime("Worker Thread " + std::to_string(i));
		WorkerThread* newThread = new WorkerThread(*this, threadName, EThreadType::Worker,
			m_refreshCondVar[(uint32_t)EThreadType::Worker],
			m_queueMutex[(uint32_t)EThreadType::Worker],
			m_pSharedTaskQueue[(uint32_t)EThreadType::Worker]);

		m_threadTypes[newThread->GetThreadId()] = EThreadType::Worker;

		m_workerThreads.Emplace(newThread);
	}

	for (uint32_t i = 0; i < numGIThreads; i++)
	{
		const auto threadName = StringHash::Runtime("GI Thread " + std::to_string(i));
		WorkerThread* newThread = new WorkerThread(*this, threadName, EThreadType::GI,
			m_refreshCondVar[(uint32_t)EThreadType::GI],
			m_queueMutex[(uint32_t)EThreadType::GI],
			m_pSharedTaskQueue[(uint32_t)EThreadType::GI]);

		m_threadTypes[newThread->GetThreadId()] = EThreadType::GI;
		m_workerThreads.Emplace(newThread);
	}

	for (uint32_t i = 0; i < numRHIThreads; i++)
	{
		const auto threadName = StringHash::Runtime("RHI Thread " + std::to_string(i));
		WorkerThread* newThread = new WorkerThread(*this, threadName, EThreadType::RHI,
			m_refreshCondVar[(uint32_t)EThreadType::RHI],
			m_queueMutex[(uint32_t)EThreadType::RHI],
			m_pSharedTaskQueue[(uint32_t)EThreadType::RHI]);

		m_threadTypes[newThread->GetThreadId()] = EThreadType::RHI;
		m_workerThreads.Emplace(newThread);
	}

	WorkerThread* newEditorThread = new WorkerThread(
		*this,
		"Editor Thread"_h,
		EThreadType::Editor,
		m_refreshCondVar[(uint32_t)EThreadType::Editor],
		m_queueMutex[(uint32_t)EThreadType::Editor],
		m_pSharedTaskQueue[(uint32_t)EThreadType::Editor]);

	m_editorThreadId = newEditorThread->GetThreadId();
	m_threadTypes[m_editorThreadId] = EThreadType::Editor;
	m_workerThreads.Emplace(newEditorThread);

	WorkerThread* newBackgroundThread = new WorkerThread(
		*this,
		"Background Thread"_h,
		EThreadType::Background,
		m_refreshCondVar[(uint32_t)EThreadType::Background],
		m_queueMutex[(uint32_t)EThreadType::Background],
		m_pSharedTaskQueue[(uint32_t)EThreadType::Background]);

	m_threadTypes[newBackgroundThread->GetThreadId()] = EThreadType::Background;
	m_workerThreads.Emplace(newBackgroundThread);

	WorkerThread* newPhysicsThread = new WorkerThread(
		*this,
		"Physics Thread"_h,
		EThreadType::Physics,
		m_refreshCondVar[(uint32_t)EThreadType::Physics],
		m_queueMutex[(uint32_t)EThreadType::Physics],
		m_pSharedTaskQueue[(uint32_t)EThreadType::Physics]);

	m_physicsThreadId = newPhysicsThread->GetThreadId();
	m_threadTypes[m_physicsThreadId] = EThreadType::Physics;
	m_workerThreads.Emplace(newPhysicsThread);

	WorkerThread* newAudioThread = new WorkerThread(
		*this,
		"Audio Thread"_h,
		EThreadType::Audio,
		m_refreshCondVar[(uint32_t)EThreadType::Audio],
		m_queueMutex[(uint32_t)EThreadType::Audio],
		m_pSharedTaskQueue[(uint32_t)EThreadType::Audio]);

	m_audioThreadId = newAudioThread->GetThreadId();
	m_threadTypes[m_audioThreadId] = EThreadType::Audio;
	m_workerThreads.Emplace(newAudioThread);

	SAILOR_LOG("Initialize Tasks::Scheduler. Logical cores: %u, Worker threads: %u, GI threads: %u, total threads: %zd",
		coresCount, numThreads, numGIThreads, m_workerThreads.Num());
}

void Scheduler::AttachCurrentThreadAsMainThread()
{
	m_mainThreadId.store(GetCurrentThreadId(), std::memory_order_release);
}

Scheduler::Scheduler()
{
#if defined(SAILOR_WEBGPU)
	// Run executes every ready task on this thread, including audio commands.
	AttachCurrentThreadAsMainThread();
	m_audioThreadId = GetMainThreadId();
#endif
}

Scheduler::~Scheduler()
{
	m_bIsTerminating = true;
#if !defined(SAILOR_WEBGPU)
	NotifyWorkerThread(EThreadType::Worker, true);
	NotifyWorkerThread(EThreadType::Render, true);
	NotifyWorkerThread(EThreadType::RHI, true);
	NotifyWorkerThread(EThreadType::Editor, true);
	NotifyWorkerThread(EThreadType::Background, true);
	NotifyWorkerThread(EThreadType::Physics, true);
	NotifyWorkerThread(EThreadType::Audio, true);
	NotifyWorkerThread(EThreadType::GI, true);
	NotifyWorkerThread(EThreadType::Present, true);

	for (auto& worker : m_workerThreads)
	{
		worker->Join();
	}

	ProcessTasksOnMainThread();

	for (auto worker : m_workerThreads)
	{
		delete worker;
	}

	m_workerThreads.Clear();
#endif

	// Pending tasks can return their sync blocks when the queues release them.
	for (auto& queue : m_pSharedTaskQueue)
	{
		queue.Clear();
	}

	TaskSyncBlock* block = nullptr;
	while (m_freeList.TryPop(block))
	{
		delete block;
	}
}

uint32_t Scheduler::GetNumWorkerThreads() const
{
	return GetNumThreads(EThreadType::Worker);
}

uint32_t Scheduler::GetNumThreads(EThreadType type) const
{
	uint32_t result = 0;
	for (const WorkerThread* worker : m_workerThreads)
	{
		result += worker->GetThreadType() == type ? 1u : 0u;
	}
	return result;
}

void Scheduler::ProcessTasksOnMainThread()
{
	SAILOR_PROFILE_FUNCTION();
	ITaskPtr pCurrentTask;
	while (TryFetchNextAvailiableTask(pCurrentTask, EThreadType::Main))
	{
		if (pCurrentTask)
		{
			SAILOR_PROFILE_SCOPE("Task Execution");
			SAILOR_PROFILE_TEXT(pCurrentTask->GetName());

			pCurrentTask->Execute();
			pCurrentTask.Clear();
		}
	}
}

void Scheduler::RunChainedTasks_Internal(const ITaskPtr& pTask, const ITaskPtr& pTaskToIgnore)
{
	for (auto& chainedTasksNext : pTask->GetChainedTasksNext())
	{
		ITaskPtr pCurrentChainedTask;
		if ((pCurrentChainedTask = chainedTasksNext.TryLock()))
		{
			if (pCurrentChainedTask != pTaskToIgnore)
			{
				// Run admits work once; a queued intermediate may still have unscheduled children.
				Run(pCurrentChainedTask, false);
				RunChainedTasks_Internal(pCurrentChainedTask, pTask);
			}
		}
	}

	ITaskPtr pCurrentChainedTask;
	if ((pCurrentChainedTask = pTask->GetChainedTaskPrev()))
	{
		if (pCurrentChainedTask == pTaskToIgnore)
		{
			return;
		}

		Run(pCurrentChainedTask, false);
		RunChainedTasks_Internal(pCurrentChainedTask, pTask);
	}
}

void Scheduler::RunChainedTasks(const ITaskPtr& pTask)
{
	RunChainedTasks_Internal(pTask, nullptr);
}

void Scheduler::Run(const ITaskPtr& pTask, bool bAutoRunChainedTasks)
{
	SAILOR_PROFILE_FUNCTION();

	if (!pTask->TryEnqueue())
	{
		return;
	}

	if (bAutoRunChainedTasks)
	{
		RunChainedTasks(pTask);
	}

#if defined(SAILOR_WEBGPU)
	// Browser builds have a single thread. Keep blocked continuations alive until their last prerequisite completes.
	if (pTask->IsReadyToStart())
	{
		pTask->Execute();
	}
	else
	{
		m_pSharedTaskQueue[0].Add(pTask);
	}
#else
	{
		std::mutex* pOutQueueMutex;
		TVector<ITaskPtr>* pOutQueue;
		std::condition_variable* pOutCondVar;

		GetThreadSyncVarsByThreadType(pTask->GetThreadType(), pOutQueueMutex, pOutQueue, pOutCondVar);

		const std::lock_guard<std::mutex> lock(*pOutQueueMutex);
		pOutQueue->Add(pTask);
	}

	NotifyWorkerThread(pTask->GetThreadType());
#endif
}

void Scheduler::Run(const ITaskPtr& pTask, DWORD threadId, bool bAutoRunChainedTasks)
{
	SAILOR_PROFILE_FUNCTION();

	if (!pTask->TryEnqueue())
	{
		return;
	}

	pTask->m_threadAffinity = threadId;

	if (bAutoRunChainedTasks)
	{
		RunChainedTasks(pTask);
	}

	auto result = m_workerThreads.FindIf(
		[&](const auto& worker)
		{
			return worker->GetThreadId() == threadId;
		});

	if (result != -1)
	{
		m_workerThreads[result]->ForcelyPushTask(pTask);
		return;
	}
	check(GetMainThreadId() == threadId);
	// Add to Main thread if cannot find the thread in workers
	{
		std::mutex* pOutQueueMutex;
		TVector<ITaskPtr>* pOutQueue;
		std::condition_variable* pOutCondVar;

		GetThreadSyncVarsByThreadType(EThreadType::Main, pOutQueueMutex, pOutQueue, pOutCondVar);

		const std::lock_guard<std::mutex> lock(*pOutQueueMutex);
		pOutQueue->Add(pTask);
	}
}

void Scheduler::GetThreadSyncVarsByThreadType(
	EThreadType threadType,
	std::mutex*& pOutQueueMutex,
	TVector<ITaskPtr>*& pOutQueue,
	std::condition_variable*& pOutCondVar)
{
	SAILOR_PROFILE_FUNCTION();

	pOutQueueMutex = &m_queueMutex[(uint32_t)threadType];
	pOutQueue = &m_pSharedTaskQueue[(uint32_t)threadType];
	pOutCondVar = &m_refreshCondVar[(uint32_t)threadType];
}

bool Scheduler::TryFetchNextAvailiableTask(ITaskPtr& pOutTask, EThreadType threadType)
{
	SAILOR_PROFILE_FUNCTION();

	std::mutex* pOutQueueMutex;
	TVector<ITaskPtr>* pOutQueue;
	std::condition_variable* pOutCondVar;

	GetThreadSyncVarsByThreadType(threadType, pOutQueueMutex, pOutQueue, pOutCondVar);

	const std::lock_guard<std::mutex> lock(*pOutQueueMutex);

	if (!(*pOutQueue).IsEmpty())
	{
		const auto result = (*pOutQueue).FindIf(
			[&](const ITaskPtr& Task)
			{
				return Task->IsReadyToStart();
			});

		if (result != -1)
		{
			pOutTask = (*pOutQueue)[result];
			(*pOutQueue).RemoveAt(result);

			return true;
		}
	}

	return false;
}

void Scheduler::NotifyTaskReady(const ITask& task)
{
#if defined(SAILOR_WEBGPU)
	auto& pending = m_pSharedTaskQueue[0];
	const auto index = pending.FindIf([&](const auto& item) { return item.GetRawPtr() == &task; });
	if (index < pending.Num())
	{
		auto ready = std::move(pending[index]);
		pending.RemoveAtSwap(index);
		ready->Execute();
	}
#else
	const DWORD threadId = task.m_threadAffinity.load();
	if (threadId == static_cast<DWORD>(-1))
	{
		NotifyWorkerThread(task.GetThreadType());
		return;
	}

	for (auto* worker : m_workerThreads)
	{
		if (worker->GetThreadId() == threadId)
		{
			worker->SetExecFlag();
			// The pool shares a condition variable, but only this worker can fetch the task.
			m_refreshCondVar[(uint32_t)worker->GetThreadType()].notify_all();
			return;
		}
	}
	// Main-thread work is drained explicitly and must not wake the task's nominal pool.
#endif
}

void Scheduler::NotifyWorkerThread(EThreadType threadType, bool bNotifyAllThreads)
{
	SAILOR_PROFILE_FUNCTION();
	std::mutex* pOutQueueMutex;
	TVector<ITaskPtr>* pOutQueue;
	std::condition_variable* pOutCondVar;

	GetThreadSyncVarsByThreadType(threadType, pOutQueueMutex, pOutQueue, pOutCondVar);

	for (uint32_t i = 0; i < m_workerThreads.Num(); i++)
	{
		if (m_workerThreads[i]->GetThreadType() == threadType)
		{
			m_workerThreads[i]->SetExecFlag();
		}
	}

	if (bNotifyAllThreads)
	{
		pOutCondVar->notify_all();
	}
	else
	{
		pOutCondVar->notify_one();
	}
}

EThreadType Scheduler::GetCurrentThreadType() const
{
	if (IsMainThread())
	{
		return EThreadType::Main;
	}

	return m_threadTypes[GetCurrentThreadId()];
}

uint32_t Scheduler::GetNumTasks(EThreadType thread) const
{
	const std::lock_guard<std::mutex> lock(m_queueMutex[(uint32_t)thread]);
	return (uint32_t)m_pSharedTaskQueue[(uint32_t)thread].Num();
}

void Scheduler::WaitIdle(const TSet<EThreadType>& threads)
{
	SAILOR_PROFILE_FUNCTION();

	bool bHasPendingTasks = false;
	do
	{
		for (const EThreadType thread : threads)
		{
			if (thread == EThreadType::Main && !IsMainThread())
			{
				continue;
			}

			if (thread == EThreadType::Main && IsMainThread())
			{
				ProcessTasksOnMainThread();
			}
			else
			{
				WaitIdle(thread);
			}
		}

		bHasPendingTasks = false;
		for (const EThreadType thread : threads)
		{
			if (thread == EThreadType::Main && !IsMainThread())
			{
				continue;
			}

			bHasPendingTasks |= GetNumTasks(thread) > 0;
			for (const WorkerThread* worker : m_workerThreads)
			{
				bHasPendingTasks |= worker->GetThreadType() == thread && worker->HasPendingTasks();
			}
		}
	} while (bHasPendingTasks);
}

void Scheduler::WaitIdle(EThreadType type)
{
	SAILOR_PROFILE_FUNCTION();

	std::mutex* pOutQueueMutex;
	TVector<ITaskPtr>* pOutQueue;
	std::condition_variable* pOutCondVar;
	TVector<ITaskPtr> waitFor;

	GetThreadSyncVarsByThreadType(type, pOutQueueMutex, pOutQueue, pOutCondVar);

	{
		const std::unique_lock<std::mutex> lock(m_queueMutex[(uint8_t)type]);
		waitFor = *pOutQueue;
	}

	do
	{
		for (auto& wait : waitFor)
		{
			wait->Wait();
		}

		{
			const std::unique_lock<std::mutex> lock(m_queueMutex[(uint8_t)type]);
			waitFor = *pOutQueue;
		}

	} while (waitFor.Num() != 0);

	for (auto& worker : m_workerThreads)
	{
		if (worker->GetThreadType() == type)
		{
			worker->WaitIdle();
		}
	}
}

bool Scheduler::IsMainThread() const
{
	return GetMainThreadId() == GetCurrentThreadId();
}

bool Scheduler::IsRendererThread() const
{
	return m_renderingThreadId == GetCurrentThreadId();
}

bool Scheduler::IsEditorThread() const
{
	return m_editorThreadId == GetCurrentThreadId();
}

bool Scheduler::IsPhysicsThread() const
{
	return m_physicsThreadId == GetCurrentThreadId();
}

bool Scheduler::IsAudioThread() const
{
	return m_audioThreadId == GetCurrentThreadId();
}

bool Scheduler::HasThread(DWORD threadId) const
{
	if (GetMainThreadId() == threadId)
	{
		return true;
	}

	return m_workerThreads.FindIf(
		[&](const auto& worker)
		{
			return worker->GetThreadId() == threadId;
		}) != -1;
}

TUniquePtr<TaskSyncBlock> Scheduler::AcquireTaskSyncBlock()
{
	TaskSyncBlock* block = nullptr;
	if (m_freeList.TryPop(block))
	{
		block->m_bCompletionFlag = false;
		return TUniquePtr<TaskSyncBlock>(block);
	}

	return TUniquePtr<TaskSyncBlock>::Make();
}

TaskSyncBlock& Scheduler::GetTaskSyncBlock(const ITask& task)
{
	return *task.m_pSyncBlock.GetRawPtr();
}

void Scheduler::ReleaseTaskSyncBlock(TUniquePtr<TaskSyncBlock> block)
{
	m_freeList.Push(block.Release());
}
