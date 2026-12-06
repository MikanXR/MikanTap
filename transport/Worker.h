#pragma once

#include "Clock.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

namespace mikantap
{
// One thread that runs tasks in the order they come due. Tasks due at the
// same time run in the order they were posted.
class Worker
{
public:
	Worker()
		: m_thread([this] { run(); })
	{
	}

	// Must not run on the worker's own thread.
	~Worker()
	{
		stop();

		if (m_thread.joinable())
		{
			m_thread.join();
		}
	}

	Worker(const Worker&)= delete;
	Worker& operator=(const Worker&)= delete;

	void post(std::function<void()> task) { postAt(nowMicros(), std::move(task)); }

	void postAfter(int64_t delayMicros, std::function<void()> task)
	{
		postAt(nowMicros() + delayMicros, std::move(task));
	}

	// A task posted after stop() is dropped.
	void postAt(int64_t dueMicros, std::function<void()> task)
	{
		{
			std::lock_guard<std::mutex> lock(m_mutex);

			if (m_isStopping)
			{
				return;
			}

			m_tasks.emplace(dueMicros, std::move(task));
		}

		m_condition.notify_all();
	}

	// Lets the task in flight finish and drops the rest. The thread itself is
	// joined by the destructor.
	void stop()
	{
		std::multimap<int64_t, std::function<void()>> dropped;

		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_isStopping= true;
			dropped.swap(m_tasks);
		}

		m_condition.notify_all();
	}

	// Waits for the thread to end. Call stop() first, and never from the
	// worker's own thread.
	void join()
	{
		if (m_thread.joinable())
		{
			m_thread.join();
		}
	}

	bool isOwnThread() const { return std::this_thread::get_id() == m_thread.get_id(); }

private:
	void run()
	{
		std::unique_lock<std::mutex> lock(m_mutex);

		while (!m_isStopping)
		{
			if (m_tasks.empty())
			{
				m_condition.wait(lock);
				continue;
			}

			const int64_t due= m_tasks.begin()->first;
			const int64_t now= nowMicros();

			if (due > now)
			{
				m_condition.wait_for(lock, std::chrono::microseconds(due - now));
				continue;
			}

			std::function<void()> task= std::move(m_tasks.begin()->second);
			m_tasks.erase(m_tasks.begin());

			lock.unlock();
			task();
			// The task's captures are released outside the lock too.
			task= nullptr;
			lock.lock();
		}
	}

	std::mutex m_mutex;
	std::condition_variable m_condition;
	std::multimap<int64_t, std::function<void()>> m_tasks;
	bool m_isStopping= false;
	// Declared last, so the thread starts with everything above in place.
	std::thread m_thread;
};
} // namespace mikantap
