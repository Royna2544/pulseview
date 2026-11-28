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

#ifndef PULSEVIEW_PV_DEVICETHREAD_HPP
#define PULSEVIEW_PV_DEVICETHREAD_HPP

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

using std::condition_variable;
using std::deque;
using std::function;
using std::mutex;

namespace pv {

/**
 * Runs the jobs posted to it one after another on a single worker thread.
 *
 * A session uses it for everything that may block on the device (opening,
 * closing, running an acquisition) so that the GUI thread never has to
 * wait for the device.
 */
class DeviceThread
{
public:
	DeviceThread();

	/**
	 * Runs the jobs that are still queued, then joins the worker thread.
	 */
	~DeviceThread();

	DeviceThread(const DeviceThread&) = delete;
	DeviceThread& operator=(const DeviceThread&) = delete;

	void post(function<void()> job);

	/// Whether the calling thread is the worker thread.
	bool is_current_thread() const;

private:
	void thread_proc();

private:
	mutex mutex_;
	condition_variable cond_;
	deque< function<void()> > jobs_;
	bool quit_;
	std::thread thread_;
};

} // namespace pv

#endif // PULSEVIEW_PV_DEVICETHREAD_HPP
