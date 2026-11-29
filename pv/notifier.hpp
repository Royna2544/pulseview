/*
 * This file is part of the PulseView project.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <http://www.gnu.org/licenses/>.
 */

#ifndef PULSEVIEW_PV_NOTIFIER_HPP
#define PULSEVIEW_PV_NOTIFIER_HPP

#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace pv {

/**
 * Wakes a worker thread that waits for new input or for being stopped.
 *
 * Every notify() is counted under the mutex, so a notification that is sent
 * after the worker last woke up, but before it starts waiting again, is not
 * lost: wait() then returns right away. Set a stop flag before calling
 * notify() to stop the worker. Workers start with seen = 0; at worst the
 * first wait() returns at once and the worker checks for work again.
 */
class Notifier
{
public:
	void notify()
	{
		{
			std::lock_guard<std::mutex> lock(mutex_);
			count_++;
		}
		cond_.notify_all();
	}

	/// Waits for a notification after the one seen last; updates seen.
	void wait(uint64_t &seen)
	{
		std::unique_lock<std::mutex> lock(mutex_);
		cond_.wait(lock, [&]() { return count_ != seen; });
		seen = count_;
	}

private:
	std::mutex mutex_;
	std::condition_variable cond_;
	uint64_t count_ = 0;
};

}  // namespace pv

#endif // PULSEVIEW_PV_NOTIFIER_HPP
