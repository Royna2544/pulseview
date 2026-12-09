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
 */

#include <deque>

#include <boost/test/unit_test.hpp>
#include <libsigrokcxx/libsigrokcxx.hpp>

#include <QApplication>
#include <QKeyEvent>

#include "pv/devicemanager.hpp"
#include "pv/devices/hardwaredevice.hpp"
#include "pv/dialogs/connect.hpp"
#include "test/test.hpp"

namespace {

struct ConnectManager : pv::DeviceManager
{
	using Ports = std::map<std::string, std::string>;

	ConnectManager() : DeviceManager(test_context(), "", false) {}

	std::shared_ptr<sigrok::Driver> find_driver(bool serial,
		std::shared_ptr<sigrok::Driver> except = nullptr)
	{
		for (const auto &entry : context()->drivers()) {
			const auto driver = entry.second;
			if (driver == except || !driver_supported(driver))
				continue;
			const bool has_serial = driver->scan_options().count(sigrok::ConfigKey::SERIALCOMM);
			if (has_serial == serial)
				return driver;
		}
		BOOST_TEST_MESSAGE("Skipping: libsigrok has no " << (except ? "additional " : "")
			<< "supported " << (serial ? "serial" : "nonserial") << " driver");
		return nullptr;
	}

	void list_serials_async(std::function<void (Ports)> done) override
	{
		pending.push_back(std::move(done));
	}

	void deliver_next()
	{
		BOOST_REQUIRE(!pending.empty());
		auto done = std::move(pending.front());
		pending.pop_front();
		done({{"ttyA", "Adapter A"}, {"ttyB", "Adapter B"}});
	}

	void driver_scan_async(std::shared_ptr<sigrok::Driver>,
		std::map<const sigrok::ConfigKey *, Glib::VariantBase> options,
		std::function<void (std::list<std::shared_ptr<pv::devices::HardwareDevice>>)> done) override
	{
		connection = Glib::VariantBase::cast_dynamic<Glib::Variant<Glib::ustring>>(
			options.at(sigrok::ConfigKey::CONN)).get();
		done({});
	}

	std::deque<std::function<void (Ports)>> pending;
	std::string connection;
};

struct PortDialog : pv::dialogs::Connect
{
	PortDialog(ConnectManager &manager) : Connect(nullptr, manager),
		drivers(findChild<QComboBox *>("drivers")),
		ports(findChild<QComboBox *>("serialDevices"))
	{
		BOOST_REQUIRE(drivers);
		BOOST_REQUIRE(ports);
	}

	void select_driver(const std::shared_ptr<sigrok::Driver> &driver)
	{
		for (int i = 0; i < drivers->count(); ++i) {
			if (drivers->itemData(i).value<std::shared_ptr<sigrok::Driver>>() == driver) {
				drivers->setCurrentIndex(i);
				drivers->activated(i);
				return;
			}
		}
		BOOST_FAIL("Connect is missing supported driver " << driver->name());
	}

	QComboBox *drivers, *ports;
};

} // namespace

BOOST_FIXTURE_TEST_SUITE(ConnectTest, ConnectManager)

BOOST_AUTO_TEST_CASE(SwitchAwayAndBack)
{
	const auto serial = find_driver(true), other = find_driver(false);
	if (!serial || !other)
		return;

	PortDialog dialog(*this);
	dialog.select_driver(serial);
	const QString waiting = dialog.ports->lineEdit()->placeholderText();
	BOOST_REQUIRE(!waiting.isEmpty());

	dialog.select_driver(other);
	BOOST_CHECK(dialog.ports->lineEdit()->placeholderText().isEmpty());
	dialog.select_driver(serial);
	BOOST_REQUIRE_EQUAL(pending.size(), 2u);

	// Both waiters receive the same port map for the same selected driver.
	deliver_next();
	BOOST_CHECK_EQUAL(dialog.ports->count(), 0);
	BOOST_CHECK(dialog.ports->lineEdit()->placeholderText() == waiting);
	deliver_next();
	BOOST_REQUIRE_EQUAL(dialog.ports->count(), 2);
	BOOST_CHECK(dialog.ports->itemData(0).toString() == "ttyA");
	BOOST_CHECK(dialog.ports->itemData(1).toString() == "ttyB");
	BOOST_CHECK(dialog.ports->lineEdit()->placeholderText().isEmpty());
}

BOOST_AUTO_TEST_CASE(SwitchBetweenSerialDrivers)
{
	const auto first = find_driver(true);
	if (!first)
		return;
	const auto second = find_driver(true, first);
	if (!second)
		return;

	PortDialog dialog(*this);
	dialog.select_driver(first);
	dialog.select_driver(second);
	dialog.select_driver(first);
	BOOST_REQUIRE_EQUAL(pending.size(), 3u);
	const QString waiting = dialog.ports->lineEdit()->placeholderText();
	BOOST_REQUIRE(!waiting.isEmpty());

	for (int i = 0; i < 2; ++i) {
		deliver_next();
		BOOST_CHECK_EQUAL(dialog.ports->count(), 0);
		BOOST_CHECK(dialog.ports->lineEdit()->placeholderText() == waiting);
	}
	deliver_next();
	BOOST_CHECK_EQUAL(dialog.ports->count(), 2);
	BOOST_CHECK(dialog.ports->lineEdit()->placeholderText().isEmpty());
}

BOOST_AUTO_TEST_CASE(CloseDuringEnumeration)
{
	const auto serial = find_driver(true);
	if (!serial)
		return;

	{
		PortDialog closing(*this);
		closing.show();
		closing.select_driver(serial);
		BOOST_REQUIRE(closing.close());
	}

	PortDialog reopened(*this);
	reopened.select_driver(serial);
	BOOST_REQUIRE_EQUAL(pending.size(), 2u);
	deliver_next();
	BOOST_CHECK_EQUAL(reopened.ports->count(), 0);
	BOOST_CHECK(!reopened.ports->lineEdit()->placeholderText().isEmpty());
	deliver_next();
	BOOST_CHECK_EQUAL(reopened.ports->count(), 2);
}

BOOST_AUTO_TEST_CASE(ManualAndDiscoveredPortConnections)
{
	const auto serial = find_driver(true);
	if (!serial)
		return;

	PortDialog dialog(*this);
	dialog.select_driver(serial);
	BOOST_REQUIRE(QMetaObject::invokeMethod(&dialog, "serial_toggled", Q_ARG(bool, true)));

	dialog.ports->setEditText("manual-one");
	BOOST_REQUIRE(QMetaObject::invokeMethod(&dialog, "scan_pressed"));
	BOOST_CHECK_EQUAL(connection, "manual-one");
	deliver_next();
	BOOST_CHECK(dialog.ports->currentText() == "manual-one");
	BOOST_REQUIRE(QMetaObject::invokeMethod(&dialog, "scan_pressed"));
	BOOST_CHECK_EQUAL(connection, "manual-one");

	dialog.ports->setEditText("manual-two");
	QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
	QApplication::sendEvent(dialog.ports->lineEdit(), &enter);
	const int manual = dialog.ports->currentIndex();
	BOOST_REQUIRE(manual >= 0);
	BOOST_REQUIRE(dialog.ports->itemText(manual) == "manual-two");
	BOOST_REQUIRE(!dialog.ports->itemData(manual).isValid());
	BOOST_REQUIRE(QMetaObject::invokeMethod(&dialog, "scan_pressed"));
	BOOST_CHECK_EQUAL(connection, "manual-two");

	const int discovered = dialog.ports->findData("ttyB");
	BOOST_REQUIRE(discovered >= 0);
	dialog.ports->setCurrentIndex(discovered);
	BOOST_REQUIRE(QMetaObject::invokeMethod(&dialog, "scan_pressed"));
	BOOST_CHECK_EQUAL(connection, "ttyB");
}

BOOST_AUTO_TEST_SUITE_END()
