/*
 * This file is part of the PulseView project.
 *
 * Copyright (C) 2013 Joel Holdsworth <joel@airwebreathe.org.uk>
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

#ifndef PULSEVIEW_PV_DEVICEMANAGER_HPP
#define PULSEVIEW_PV_DEVICEMANAGER_HPP

#include <functional>
#include <list>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

using std::function;
using std::list;
using std::map;
using std::set;
using std::shared_ptr;
using std::string;
using std::vector;

namespace Glib {
class VariantBase;
}

namespace sigrok {
class ConfigKey;
class Context;
class Driver;
class HardwareDevice;
}

class QString;

using sigrok::ConfigKey;

namespace pv {

namespace devices {
class Device;
class HardwareDevice;
}

class DeviceThread;
class Session;

class DeviceManager
{
public:
	DeviceManager(shared_ptr<sigrok::Context> context,
		std::string driver, bool do_scan);

	virtual ~DeviceManager();

	const shared_ptr<sigrok::Context>& context() const;

	shared_ptr<sigrok::Context> context();

	const list< shared_ptr<devices::HardwareDevice> >& devices() const;
	shared_ptr<devices::HardwareDevice> user_spec_device() const;

	bool driver_supported(shared_ptr<sigrok::Driver> driver) const;

	list< shared_ptr<devices::HardwareDevice> > driver_scan(
		shared_ptr<sigrok::Driver> driver,
		map<const sigrok::ConfigKey *, Glib::VariantBase> drvopts);

	/**
	 * Like driver_scan(), but the driver scans on a worker thread so that
	 * slow scans (serial ports, network) do not block the GUI. The device
	 * list is updated and done is called on the GUI thread afterwards.
	 */
	virtual void driver_scan_async(shared_ptr<sigrok::Driver> driver,
		map<const sigrok::ConfigKey *, Glib::VariantBase> drvopts,
		function<void (list< shared_ptr<devices::HardwareDevice> >)> done);

	/**
	 * Lists the serial ports (including Bluetooth and HID ones) on a
	 * worker thread: the Bluetooth scan alone takes seconds. done is called
	 * on the GUI thread with the ports and their descriptions. Requests
	 * made while a listing runs get its result.
	 */
	virtual void list_serials_async(function<void (map<string, string>)> done);

	const map<string, string> get_device_info(
		const shared_ptr<devices::Device> device);

	const shared_ptr<devices::HardwareDevice> find_device_from_info(
		const map<string, string> search_info);

private:
	/// Async scans and serial enumeration share one worker for backend access.
	DeviceThread &scan_thread();

	/// Runs the driver's scan; may be called on any thread.
	static vector< shared_ptr<sigrok::HardwareDevice> > scan_devices(
		shared_ptr<sigrok::Driver> driver,
		const map<const sigrok::ConfigKey *, Glib::VariantBase> &drvopts);

	/// Replaces the devices of driver in the device list.
	list< shared_ptr<devices::HardwareDevice> > add_scanned_devices(
		shared_ptr<sigrok::Driver> driver,
		const vector< shared_ptr<sigrok::HardwareDevice> > &found);

	bool compare_devices(shared_ptr<devices::Device> a,
		shared_ptr<devices::Device> b);

	static map<const ConfigKey *, Glib::VariantBase>
	drive_scan_options(vector<string> user_spec,
		set<const ConfigKey *> driver_opts);

protected:
	shared_ptr<sigrok::Context> context_;
	list< shared_ptr<devices::HardwareDevice> > devices_;
	shared_ptr<devices::HardwareDevice> user_spec_device_;

	std::unique_ptr<DeviceThread> scan_thread_;
	list< function<void (map<string, string>)> > serial_waiters_;
	/// Expires with the device manager; guards queued scan completions
	shared_ptr<bool> alive_;
};

} // namespace pv

#endif // PULSEVIEW_PV_DEVICEMANAGER_HPP
