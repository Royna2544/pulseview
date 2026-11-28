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

#include "devicethread.hpp"

using std::lock_guard;
using std::unique_lock;

namespace pv {

DeviceThread::DeviceThread() :
	quit_(false),
	thread_(&DeviceThread::thread_proc, this)
{
}

DeviceThread::~DeviceThread()
{
	{
		lock_guard<mutex> lock(mutex_);
		quit_ = true;
	}
	cond_.notify_one();

	thread_.join();
}

void DeviceThread::post(function<void()> job)
{
	{
		lock_guard<mutex> lock(mutex_);
		jobs_.push_back(std::move(job));
	}
	cond_.notify_one();
}

bool DeviceThread::is_current_thread() const
{
	return std::this_thread::get_id() == thread_.get_id();
}

void DeviceThread::thread_proc()
{
	while (true) {
		function<void()> job;

		{
			unique_lock<mutex> lock(mutex_);
			cond_.wait(lock, [&] { return quit_ || !jobs_.empty(); });

			if (jobs_.empty())
				return;  // quit_ is set and nothing is left to do

			job = std::move(jobs_.front());
			jobs_.pop_front();
		}

		job();
	}
}

} // namespace pv
