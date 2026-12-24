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

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <limits>
#include <list>
#include <memory>
#include <set>
#include <thread>
#include <vector>

#include <boost/test/unit_test.hpp>

#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QMainWindow>
#include <QMouseEvent>
#include <QSettings>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QTimer>

#ifdef ENABLE_DECODE
#include <libsigrokdecode/libsigrokdecode.h> /* First, so we avoid a _POSIX_C_SOURCE warning. */
#endif

#include <libsigrokcxx/libsigrokcxx.hpp>

#include "pv/devicemanager.hpp"
#include "pv/globalsettings.hpp"
#include "pv/data/analog.hpp"
#include "pv/data/analogsegment.hpp"
#include "pv/data/logic.hpp"
#include "pv/data/logicsegment.hpp"
#include "pv/data/mathsignal.hpp"
#include "pv/data/signalbase.hpp"
#include "pv/devices/hardwaredevice.hpp"
#include "pv/devices/inputfile.hpp"
#include "pv/devices/sessionfile.hpp"
#include "pv/logging.hpp"
#include "pv/dialogs/storeprogress.hpp"
#include "pv/session.hpp"
#include "pv/storesession.hpp"
#include "pv/toolbars/mainbar.hpp"
#include "pv/views/trace/view.hpp"
#include "test/test.hpp"

#ifdef ENABLE_DECODE
#include "pv/data/decodesignal.hpp"
#include "pv/data/decode/decoder.hpp"
#include "pv/data/decode/row.hpp"
#include "pv/views/decoder_binary/view.hpp"
#include "pv/views/trace/logicsignal.hpp"
#endif

using std::make_shared;
using std::shared_ptr;
using std::vector;

using pv::Session;

/*
 * The tests use the demo driver. Set PV_TEST_DRIVER (e.g. to "fx2lafw") to
 * run them against real hardware, PV_TEST_SAMPLERATE to select the rate,
 * PV_TEST_CHANNELS to enable only the first n logic channels and
 * PV_TEST_TRIGGER=f to wait for a falling edge on the first channel.
 */
namespace {

const char *test_driver()
{
	const char *driver = getenv("PV_TEST_DRIVER");
	return (driver && *driver) ? driver : "demo";
}

/**
 * Runs the event loop and records the longest time the GUI thread did not
 * get to process a 1 ms timer.
 */
class EventLoopWatch
{
public:
	EventLoopWatch() :
		max_gap_ms_(0)
	{
		timer_.setInterval(1);
		QObject::connect(&timer_, &QTimer::timeout, [this]() {
			max_gap_ms_ = std::max(max_gap_ms_, elapsed_.restart());
		});
		elapsed_.start();
		timer_.start();
	}

	/// Processes events until pred() holds or timeout_ms passed.
	template<typename Pred>
	bool wait_for(Pred pred, int timeout_ms)
	{
		QElapsedTimer t;
		t.start();
		while (!pred()) {
			if (t.elapsed() > timeout_ms)
				return false;
			QApplication::processEvents(QEventLoop::AllEvents, 1);
		}
		return true;
	}

	qint64 max_gap_ms() const { return max_gap_ms_; }
	void reset() { max_gap_ms_ = 0; elapsed_.restart(); }

private:
	QTimer timer_;
	QElapsedTimer elapsed_;
	qint64 max_gap_ms_;
};

struct SessionFixture
{
	SessionFixture()
	{
		device_manager = make_shared<pv::DeviceManager>(test_context(),
			test_driver(), false);
		device = device_manager->user_spec_device();
		BOOST_REQUIRE_MESSAGE(device, "No device found for driver " << test_driver());

		session = make_shared<Session>(*device_manager, "test");

		// The state also changes on the device thread; the context object
		// makes this a queued call on the GUI thread
		QObject::connect(session.get(), &Session::capture_state_changed,
			session.get(), [this](int state) { states.push_back(state); });
	}

	~SessionFixture()
	{
		session.reset();
	}

	bool open_device()
	{
		bool done = false, ok = false;
		session->set_device(device, [&](bool result) { done = true; ok = result; });
		watch.wait_for([&]() { return done; }, 10000);
		return ok;
	}

	void configure(uint64_t limit_samples)
	{
		shared_ptr<sigrok::Device> sr_dev = device->device();
		const char *channels = getenv("PV_TEST_CHANNELS");
		if (channels && *channels) {
			unsigned int n = strtoul(channels, nullptr, 0), i = 0;
			for (auto ch : sr_dev->channels())
				if (ch->type() == sigrok::ChannelType::LOGIC)
					ch->set_enabled(i++ < n);
		}

		const char *rate = getenv("PV_TEST_SAMPLERATE");
		if (rate && *rate)
			sr_dev->config_set(sigrok::ConfigKey::SAMPLERATE,
				Glib::Variant<guint64>::create(strtoull(rate, nullptr, 0)));
		// 0 means no limit, which is the default
		if (limit_samples)
			sr_dev->config_set(sigrok::ConfigKey::LIMIT_SAMPLES,
				Glib::Variant<guint64>::create(limit_samples));
	}

	/// Sets a trigger on the first logic channel that never fires.
	void set_unreachable_trigger()
	{
		shared_ptr<sigrok::Device> sr_dev = device->device();
		shared_ptr<sigrok::Channel> channel;
		for (auto ch : sr_dev->channels())
			if (ch->type() == sigrok::ChannelType::LOGIC) {
				channel = ch;
				break;
			}
		BOOST_REQUIRE(channel);

		// The demo driver can keep all logic channels low
		if (device->hardware_device()->driver()->name() == "demo")
			for (auto& entry : sr_dev->channel_groups())
				if (entry.first == "Logic")
					entry.second->config_set(sigrok::ConfigKey::PATTERN_MODE,
						Glib::Variant<Glib::ustring>::create("all-low"));

		const char *match = getenv("PV_TEST_TRIGGER");
		const sigrok::TriggerMatchType *type = (match && *match == 'f') ?
			sigrok::TriggerMatchType::FALLING : sigrok::TriggerMatchType::ONE;

		shared_ptr<sigrok::Trigger> trigger =
			Session::sr_context->create_trigger("pv-test");
		trigger->add_stage()->add_match(channel, type);
		session->session()->set_trigger(trigger);
	}

	/// Captures n samples of random data on the demo device.
	void capture_random(uint64_t n)
	{
		BOOST_REQUIRE(open_device());
		for (auto& entry : device->device()->channel_groups())
			if (entry.first == "Logic")
				entry.second->config_set(sigrok::ConfigKey::PATTERN_MODE,
					Glib::Variant<Glib::ustring>::create("random"));
		configure(n);

		session->start_capture([](const QString) {});
		BOOST_REQUIRE(watch.wait_for([&]() {
			return Session::is_idle(session->get_capture_state()); }, 60000));
		BOOST_REQUIRE_EQUAL(session->get_segment_sample_count(0), n);
	}

	bool wait_state(int state, int timeout_ms)
	{
		return watch.wait_for([&]() {
			return session->get_capture_state() == state; }, timeout_ms);
	}

	shared_ptr<pv::DeviceManager> device_manager;
	shared_ptr<pv::devices::HardwareDevice> device;
	shared_ptr<Session> session;
	vector<int> states;
	EventLoopWatch watch;
};

}  // namespace

/// Signals that are worked on by their own threads.
struct WorkerFixture : public SessionFixture
{
	static const uint64_t N = 10000000;

	shared_ptr<pv::data::SignalBase> first_analog()
	{
		for (auto& sb : session->signalbases())
			if (sb->type() == pv::data::SignalBase::AnalogChannel)
				return sb;
		return nullptr;
	}

	static uint64_t converted(const shared_ptr<pv::data::SignalBase>& sb)
	{
		shared_ptr<pv::data::Logic> logic = sb->logic_data();
		return (logic && !logic->logic_segments().empty()) ?
			logic->logic_segments().front()->get_sample_count() : 0;
	}

	static uint64_t generated(const shared_ptr<pv::data::MathSignal>& ms)
	{
		shared_ptr<pv::data::Analog> analog = ms->analog_data();
		return (analog && !analog->analog_segments().empty()) ?
			analog->analog_segments().front()->get_sample_count() : 0;
	}
};

BOOST_FIXTURE_TEST_SUITE(WorkerTest, WorkerFixture)

BOOST_AUTO_TEST_CASE(ConversionRestart)
{
	if (device->hardware_device()->driver()->name() != "demo")
		return;

	capture_random(N);
	shared_ptr<pv::data::SignalBase> sb = first_analog();
	BOOST_REQUIRE(sb);

	qint64 max_ms = 0;
	for (int i = 0; i < 5; i++) {
		sb->set_conversion_type((i % 2) ? pv::data::SignalBase::A2LConversionBySchmittTrigger :
			pv::data::SignalBase::A2LConversionByThreshold);
		BOOST_REQUIRE(watch.wait_for([&]() { return converted(sb) > 0; }, 60000));

		// Change it while the conversion is running
		QElapsedTimer t;
		t.start();
		sb->set_conversion_type(pv::data::SignalBase::NoConversion);
		max_ms = std::max(max_ms, t.elapsed());
	}

	sb->set_conversion_type(pv::data::SignalBase::A2LConversionByThreshold);
	BOOST_REQUIRE(watch.wait_for([&]() { return converted(sb) >= N; }, 120000));
	BOOST_TEST_MESSAGE("ConversionRestart: changing the conversion blocked up to "
		<< max_ms << " ms");
}

BOOST_AUTO_TEST_CASE(MathRestart)
{
	if (device->hardware_device()->driver()->name() != "demo")
		return;

	capture_random(N);
	shared_ptr<pv::data::SignalBase> sb = first_analog();
	BOOST_REQUIRE(sb);

	auto ms = make_shared<pv::data::MathSignal>(*session);
	session->add_generated_signal(ms);

	qint64 max_ms = 0;
	for (int i = 0; i < 5; i++) {
		ms->set_expression(sb->name() + ((i % 2) ? " * 3" : " * 2"));
		BOOST_REQUIRE(watch.wait_for([&]() { return generated(ms) > 0; }, 60000));

		QElapsedTimer t;
		t.start();
		ms->set_expression(sb->name() + " + 1");
		max_ms = std::max(max_ms, t.elapsed());
		BOOST_REQUIRE(watch.wait_for([&]() { return generated(ms) > 0; }, 60000));
	}

	BOOST_REQUIRE(watch.wait_for([&]() { return generated(ms) >= N; }, 120000));
	BOOST_TEST_MESSAGE("MathRestart: changing the expression blocked up to "
		<< max_ms << " ms");
	session->remove_generated_signal(ms);
}

BOOST_AUTO_TEST_CASE(SaveCancel)
{
	if (device->hardware_device()->driver()->name() != "demo")
		return;

	capture_random(N);

	QTemporaryDir dir;
	BOOST_REQUIRE(dir.isValid());
	const std::string file = dir.filePath("cancel.sr").toStdString();

	pv::StoreSession store(file,
		Session::sr_context->output_formats()["srzip"],
		std::map<std::string, Glib::VariantBase>(), std::make_pair(0, 0), *session);
	BOOST_REQUIRE_MESSAGE(store.start(), store.error().toStdString());

	// Cancel once the first block is being written
	BOOST_REQUIRE(watch.wait_for([&]() { return store.progress().first > 0; }, 60000));
	QElapsedTimer t;
	t.start();
	store.cancel();
	store.wait();
	BOOST_TEST_MESSAGE("SaveCancel: StoreSession cancel() + wait() took " << t.elapsed() << " ms");
	BOOST_CHECK(!session->data_saved());
}

BOOST_AUTO_TEST_CASE(SaveToFullDisk)
{
	if (device->hardware_device()->driver()->name() != "demo")
		return;
	if (!QFile::exists("/dev/full"))
		return;

	capture_random(100000);

	pv::StoreSession store("/dev/full",
		Session::sr_context->output_formats()["csv"],
		std::map<std::string, Glib::VariantBase>(), std::make_pair(0, 0), *session);

	bool successful = false;
	QObject::connect(&store, &pv::StoreSession::store_successful,
		[&]() { successful = true; });
	BOOST_REQUIRE_MESSAGE(store.start(), store.error().toStdString());
	store.wait();
	watch.wait_for([]() { return false; }, 50);

	BOOST_TEST_MESSAGE("SaveToFullDisk: " << store.error().toStdString());
	BOOST_CHECK(!store.error().isEmpty());
	BOOST_CHECK(!successful);
}

BOOST_AUTO_TEST_CASE(SaveDialogClose)
{
	if (device->hardware_device()->driver()->name() != "demo")
		return;

	capture_random(N);

	QTemporaryDir dir;
	BOOST_REQUIRE(dir.isValid());

	auto *dlg = new pv::dialogs::StoreProgress(dir.filePath("close.sr"),
		Session::sr_context->output_formats()["srzip"],
		std::map<std::string, Glib::VariantBase>(), std::make_pair(0, 0), *session);
	bool destroyed = false;
	QObject::connect(dlg, &QObject::destroyed, [&]() { destroyed = true; });
	dlg->run();
	BOOST_REQUIRE(watch.wait_for([&]() { return dlg->value() > 0; }, 60000));

	// What the Cancel button and closing the window lead to
	watch.reset();
	QElapsedTimer t;
	t.start();
	dlg->close();
	const qint64 close_ms = t.elapsed();

	BOOST_REQUIRE(watch.wait_for([&]() { return destroyed; }, 10000));
	BOOST_TEST_MESSAGE("SaveDialogClose: close() took " << close_ms
		<< " ms, dialog deleted after " << t.elapsed() << " ms, max GUI stall "
		<< watch.max_gap_ms() << " ms");
	BOOST_CHECK(close_ms < 50);
	BOOST_CHECK(watch.max_gap_ms() < 100);
	BOOST_CHECK(!session->data_saved());
}

BOOST_AUTO_TEST_CASE(SaveDuringCapture)
{
	if (device->hardware_device()->driver()->name() != "demo")
		return;

	BOOST_REQUIRE(open_device());
	configure(0);

	auto view = make_shared<pv::views::trace::View>(*session, true, nullptr);
	session->register_view(view);
	auto bar = make_shared<pv::toolbars::MainBar>(*session, nullptr, view.get());
	session->set_main_bar(bar);

	QTemporaryDir dir;
	BOOST_REQUIRE(dir.isValid());

	session->start_capture([](const QString) {});
	BOOST_REQUIRE(watch.wait_for([&]() {
		return session->get_segment_sample_count(0) > 0; }, 10000));

	session->set_save_path(dir.path());
	session->set_name("during.sr");
	bar->action_save()->trigger();

	BOOST_REQUIRE(watch.wait_for([&]() {
		return Session::is_idle(session->get_capture_state()) &&
			session->data_saved(); }, 30000));
	// Make sure no queued completion flips data_saved_ back to false
	watch.wait_for([]() { return false; }, 100);
	BOOST_CHECK_EQUAL(session->get_capture_state(), Session::Stopped);
	BOOST_CHECK(session->data_saved());

	// Wait for StoreProgress to finish deleting itself before checking the file
	Session loaded(*device_manager, "loaded");
	bool opened = false;
	loaded.set_device(make_shared<pv::devices::SessionFile>(
		Session::sr_context, dir.filePath("during.sr").toStdString()),
		[&](bool ok) { opened = ok; });
	BOOST_REQUIRE(watch.wait_for([&]() { return opened; }, 10000));
	loaded.start_capture([](const QString) {});
	BOOST_REQUIRE(watch.wait_for([&]() {
		return loaded.get_capture_state() == Session::Stopped &&
			loaded.get_segment_sample_count(0) > 0; }, 10000));
	BOOST_CHECK_EQUAL(loaded.get_segment_sample_count(0),
		session->get_segment_sample_count(0));

	session->deregister_view(view);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_FIXTURE_TEST_SUITE(ScanTest, SessionFixture)

BOOST_AUTO_TEST_CASE(AsyncScan)
{
	shared_ptr<sigrok::Driver> driver = device->hardware_device()->driver();

	bool done = false;
	std::list< shared_ptr<pv::devices::HardwareDevice> > found;
	watch.reset();
	QElapsedTimer t;
	t.start();
	device_manager->driver_scan_async(driver, {},
		[&](std::list< shared_ptr<pv::devices::HardwareDevice> > devices) {
			done = true;
			found = devices;
		});
	const qint64 call_ms = t.elapsed();

	// The result arrives through the event loop
	BOOST_CHECK(!done);
	BOOST_REQUIRE(watch.wait_for([&]() { return done; }, 30000));
	BOOST_TEST_MESSAGE("AsyncScan (" << driver->name() << "): call took " << call_ms
		<< " ms, scan " << t.elapsed() << " ms, max GUI stall " << watch.max_gap_ms() << " ms");
	BOOST_CHECK(!found.empty());
	for (const auto& d : found)
		BOOST_CHECK(std::find(device_manager->devices().begin(),
			device_manager->devices().end(), d) != device_manager->devices().end());
}

BOOST_AUTO_TEST_CASE(ScanKeepsOpenDevice)
{
	BOOST_REQUIRE(open_device());

	auto scan = [&]() {
		bool done = false;
		device_manager->driver_scan_async(device->hardware_device()->driver(), {},
			[&](std::list< shared_ptr<pv::devices::HardwareDevice> >) {
				done = true;
			});
		BOOST_REQUIRE(watch.wait_for([&]() { return done; }, 30000));
	};
	auto listed = [&]() {
		const auto& devices = device_manager->devices();
		return std::count(devices.begin(), devices.end(), device);
	};

	// It may not even be found again while a session has it open
	scan();
	BOOST_CHECK_EQUAL(listed(), 1);
	BOOST_CHECK(session->device() == device);

	// Once it isn't used any more, the scan replaces it
	const size_t count = device_manager->devices().size();
	session.reset();
	scan();
	BOOST_CHECK_EQUAL(listed(), 0);
	BOOST_CHECK(device_manager->devices().size() <= count);
}

BOOST_AUTO_TEST_CASE(ScanOutlivedByCompletion)
{
	// Destruction joins the worker, leaving its queued GUI completions to drain.
	auto dm = make_shared<pv::DeviceManager>(Session::sr_context, "", false);
	bool called = false, listed = false;
	dm->list_serials_async([&](map<string, string>) { listed = true; });
	dm->driver_scan_async(device->hardware_device()->driver(), {},
		[&](std::list< shared_ptr<pv::devices::HardwareDevice> >) { called = true; });
	dm.reset();
	QCoreApplication::sendPostedEvents(QApplication::instance(), QEvent::MetaCall);
	BOOST_CHECK(!called);
	BOOST_CHECK(!listed);
}

BOOST_AUTO_TEST_CASE(SerialListingBeforeScan)
{
	const auto gui = std::this_thread::get_id();
	unsigned int listings = 0;
	bool scanned = false;
	map<string, string> first;
	auto listed = [&](map<string, string> ports) {
		BOOST_CHECK(std::this_thread::get_id() == gui);
		if (listings++ == 0)
			first = ports;
		else
			BOOST_CHECK(first == ports);
	};
	device_manager->list_serials_async(listed);
	device_manager->list_serials_async(listed);
	device_manager->driver_scan_async(device->hardware_device()->driver(), {},
		[&](std::list< shared_ptr<pv::devices::HardwareDevice> >) {
			BOOST_CHECK_EQUAL(listings, 2u);
			scanned = true;
		});
	BOOST_CHECK_EQUAL(listings, 0u);
	BOOST_CHECK(!scanned);
	BOOST_REQUIRE(watch.wait_for([&]() { return scanned; }, 60000));
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_FIXTURE_TEST_SUITE(SessionTest, SessionFixture)

BOOST_AUTO_TEST_CASE(OpenIsAsynchronous)
{
	bool done = false;
	session->set_device(device, [&](bool) { done = true; });

	// set_device() returns before the device is open
	BOOST_CHECK(!done);
	BOOST_CHECK(session->device_opening());
	BOOST_CHECK(!session->device());

	BOOST_REQUIRE(watch.wait_for([&]() { return done; }, 10000));
	BOOST_CHECK(!session->device_opening());
	BOOST_CHECK(session->device() == device);
	BOOST_CHECK(!session->signalbases().empty());
}

BOOST_AUTO_TEST_CASE(DestroyedMidOpen)
{
	// Destroy right away while the open job is queued or running
	{
		Session transient(*device_manager, "transient");
		transient.set_device(device);
		BOOST_CHECK(transient.device_opening());
	}
	if (device->session())
		BOOST_CHECK(device->session()->devices().empty());

	// Destroy after the worker thread opened the device, before
	// on_device_opened() gets to run on the event loop
	{
		Session transient(*device_manager, "transient");
		transient.set_device(device);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		BOOST_CHECK(transient.device_opening());
		BOOST_CHECK(!transient.device());
	}
	if (device->session())
		BOOST_CHECK(device->session()->devices().empty());

	// The device can still be opened and used afterwards
	BOOST_REQUIRE(open_device());
}

BOOST_AUTO_TEST_CASE(RunToCompletion)
{
	BOOST_REQUIRE(open_device());
	configure(100000);

	watch.reset();
	session->start_capture([](const QString) {});
	BOOST_CHECK_EQUAL(session->get_capture_state(), Session::Starting);

	BOOST_REQUIRE(watch.wait_for([&]() {
		return Session::is_idle(session->get_capture_state()); }, 10000));
	BOOST_CHECK_EQUAL(session->get_capture_state(), Session::Stopped);
	BOOST_CHECK(session->last_error().isEmpty());
	BOOST_CHECK_EQUAL(session->get_segment_sample_count(0), 100000u);

	BOOST_REQUIRE(states.size() >= 3);
	BOOST_CHECK_EQUAL(states.front(), Session::Starting);
	BOOST_CHECK(std::find(states.begin(), states.end(), Session::Running) != states.end());
	BOOST_CHECK_EQUAL(states.back(), Session::Stopped);
	BOOST_TEST_MESSAGE("RunToCompletion: max GUI stall " << watch.max_gap_ms() << " ms");
}

BOOST_AUTO_TEST_CASE(StopWhileAwaitingTrigger)
{
	BOOST_REQUIRE(open_device());
	configure(0);
	set_unreachable_trigger();

	session->start_capture([](const QString) {});
	BOOST_REQUIRE(wait_state(Session::AwaitingTrigger, 10000));

	// Keep waiting for the trigger for a while
	BOOST_CHECK(!watch.wait_for([&]() {
		return session->get_capture_state() != Session::AwaitingTrigger; }, 1000));

	watch.reset();
	QElapsedTimer t;
	t.start();
	session->stop_capture();
	const qint64 stop_call_ms = t.elapsed();
	BOOST_CHECK_EQUAL(session->get_capture_state(), Session::Stopping);

	BOOST_REQUIRE(wait_state(Session::Stopped, 10000));
	BOOST_TEST_MESSAGE("StopWhileAwaitingTrigger: stop_capture() took " << stop_call_ms
		<< " ms, stopped after " << t.elapsed() << " ms, max GUI stall "
		<< watch.max_gap_ms() << " ms");
	BOOST_CHECK(stop_call_ms < 50);
	BOOST_CHECK(watch.max_gap_ms() < 100);
}

BOOST_AUTO_TEST_CASE(StopWhileStarting)
{
	BOOST_REQUIRE(open_device());
	configure(0);
	set_unreachable_trigger();

	session->start_capture([](const QString) {});
	session->stop_capture();

	BOOST_REQUIRE(wait_state(Session::Stopped, 10000));
	BOOST_CHECK(std::find(states.begin(), states.end(), Session::Stopping) != states.end());
}

BOOST_AUTO_TEST_CASE(StopInputFileWhileStarting)
{
	const auto formats = Session::sr_context->input_formats();
	const auto it = formats.find("binary");
	if (it == formats.end())
		return;

	// 12 MiB is three InputFile chunks: open() buffers the first 4 MiB, and
	// run() reads the remaining 8 MiB unless stopped before the loop
	QTemporaryDir dir;
	BOOST_REQUIRE(dir.isValid());
	const QString path = dir.filePath("samples.bin");
	const uint64_t total_samples = 12u * 1024 * 1024;
	{
		QFile f(path);
		BOOST_REQUIRE(f.open(QIODevice::WriteOnly));
		const QByteArray block(1024 * 1024, '\x55');
		for (int i = 0; i < 12; i++)
			BOOST_REQUIRE_EQUAL(f.write(block), block.size());
	}

	auto input_file = make_shared<pv::devices::InputFile>(
		Session::sr_context, path.toStdString(), it->second,
		std::map<std::string, Glib::VariantBase>());
	bool opened = false;
	session->set_device(input_file, [&](bool ok) { opened = ok; });
	BOOST_REQUIRE(watch.wait_for([&]() { return opened; }, 10000));

	// Exact sequence acquisition_proc() runs when stopped during Starting:
	// only the 4 MiB buffered during open() may be flushed, not the whole file
	input_file->start();
	input_file->stop();
	input_file->run();
	BOOST_CHECK_LT(session->get_segment_sample_count(0), total_samples);

	// Reloading afterwards still reads the full file
	session->start_capture([](const QString) {});
	BOOST_REQUIRE(watch.wait_for([&]() {
		return session->get_capture_state() == Session::Stopped &&
			session->get_segment_sample_count(0) == total_samples; }, 10000));

	// A reload stopped during Starting loads nothing at all
	for (auto& sb : session->signalbases())
		sb->clear_sample_data();
	input_file->start();
	input_file->stop();
	input_file->run();
	BOOST_CHECK_EQUAL(session->signalbases().front()->logic_data()->logic_segments().size(), 0u);
}

BOOST_AUTO_TEST_CASE(RestartAndReopenAreDeferred)
{
	BOOST_REQUIRE(open_device());
	configure(0);
	set_unreachable_trigger();

	session->start_capture([](const QString) {});
	BOOST_REQUIRE(wait_state(Session::AwaitingTrigger, 10000));

	// Selecting the device again stops the capture first and reopens the
	// device once the acquisition ended
	bool reopened = false;
	session->set_device(device, [&](bool ok) { reopened = ok; });
	BOOST_CHECK_EQUAL(session->get_capture_state(), Session::Stopping);
	BOOST_REQUIRE(watch.wait_for([&]() { return reopened; }, 10000));
	BOOST_CHECK_EQUAL(session->get_capture_state(), Session::Stopped);
	BOOST_CHECK(session->device() == device);
}

BOOST_AUTO_TEST_CASE(DriverErrorIsReported)
{
	// Needs a device that rejects a configuration only when starting
	if (device->hardware_device()->driver()->name() != "fx2lafw")
		return;

	BOOST_REQUIRE(open_device());

	// 16 channels cannot be sampled at 24 MHz
	shared_ptr<sigrok::Device> sr_dev = device->device();
	for (auto ch : sr_dev->channels())
		ch->set_enabled(true);
	sr_dev->config_set(sigrok::ConfigKey::SAMPLERATE,
		Glib::Variant<guint64>::create(24000000));

	QString reported;
	session->start_capture([&](const QString msg) { reported = msg; });

	BOOST_REQUIRE(wait_state(Session::Failed, 10000));
	BOOST_TEST_MESSAGE("DriverErrorIsReported: " << reported);
	BOOST_CHECK(reported.contains("16-bit samples"));
	BOOST_CHECK(reported == session->last_error());
}

BOOST_AUTO_TEST_CASE(NonFatalLogErrorDoesNotFailCapture)
{
	BOOST_REQUIRE(open_device());
	configure(10000);

	// Simulate a non-fatal sr_err logged on the device thread mid-capture
	bool logged = false;
	QMetaObject::Connection conn = QObject::connect(
		session.get(), &Session::data_received, session.get(), [&]() {
			if (!logged) {
				logged = true;
				pv::LogCapture::record(true, "non-fatal driver error");
			}
		}, Qt::DirectConnection);

	QString reported;
	session->start_capture([&](const QString msg) { reported = msg; });
	BOOST_REQUIRE(watch.wait_for([&]() {
		return Session::is_idle(session->get_capture_state()); }, 10000));
	QObject::disconnect(conn);

	BOOST_CHECK(logged);
	BOOST_CHECK_EQUAL(session->get_capture_state(), Session::Stopped);
	BOOST_CHECK(session->last_error().isEmpty());
	BOOST_CHECK(reported.isEmpty());
	BOOST_CHECK_EQUAL(session->get_segment_sample_count(0), 10000u);
}

BOOST_AUTO_TEST_CASE(LogErrorBeforeUserStopDoesNotFailCapture)
{
	BOOST_REQUIRE(open_device());
	configure(0);

	// Non-fatal sr_err in a continuous capture that the user then stops
	bool logged = false;
	QMetaObject::Connection conn = QObject::connect(
		session.get(), &Session::data_received, session.get(), [&]() {
			if (!logged) {
				logged = true;
				pv::LogCapture::record(true, "non-fatal driver error");
			}
		}, Qt::DirectConnection);

	QString reported;
	session->start_capture([&](const QString msg) { reported = msg; });
	BOOST_REQUIRE(watch.wait_for([&]() { return logged; }, 10000));
	session->stop_capture();
	BOOST_REQUIRE(watch.wait_for([&]() {
		return Session::is_idle(session->get_capture_state()); }, 10000));
	QObject::disconnect(conn);

	BOOST_CHECK_EQUAL(session->get_capture_state(), Session::Stopped);
	BOOST_CHECK(session->last_error().isEmpty());
	BOOST_CHECK(reported.isEmpty());
}

BOOST_AUTO_TEST_CASE(RestoreReportsCompletion)
{
	// What Session::save_settings() writes for a hardware device, plus one
	// channel setting to check that the setup is applied after opening
	QTemporaryFile file;
	BOOST_REQUIRE(file.open());
	QSettings settings(file.fileName(), QSettings::IniFormat);
	settings.setValue("device_type", "hardware");
	settings.beginGroup("device");
	for (const auto& entry : device_manager->get_device_info(device))
		settings.setValue(QString::fromStdString(entry.first),
			QString::fromStdString(entry.second));
	settings.endGroup();
	const QString first_channel = QString::fromStdString(
		device->device()->channels().front()->name());
	settings.setValue(first_channel + "/name", "restored-name");

	Session restored(*device_manager, "restored");
	bool done = false, ok = false;
	watch.reset();
	restored.restore_settings(settings, [&](bool r) { done = true; ok = r; });

	// Opening runs on the device thread
	BOOST_CHECK(!done);
	BOOST_REQUIRE(watch.wait_for([&]() { return done; }, 10000));
	BOOST_CHECK(ok);
	BOOST_CHECK(restored.device() == device);
	bool renamed = false;
	for (const auto& base : restored.signalbases())
		if (base->internal_name() == first_channel)
			renamed = (base->name() == "restored-name");
	BOOST_CHECK(renamed);
	BOOST_TEST_MESSAGE("RestoreReportsCompletion: max GUI stall " << watch.max_gap_ms() << " ms");
}

BOOST_AUTO_TEST_CASE(SetupHasRateCountAndTrigger)
{
	if (device->hardware_device()->driver()->name() != "demo")
		return;

	BOOST_REQUIRE(open_device());
	auto view = make_shared<pv::views::trace::View>(*session, true, nullptr);
	session->register_view(view);
	auto bar = make_shared<pv::toolbars::MainBar>(*session, nullptr, view.get());
	session->set_main_bar(bar);

	const shared_ptr<sigrok::Device> sr_dev = device->device();
	auto set = [&](const sigrok::ConfigKey *key, uint64_t value) {
		sr_dev->config_set(key, Glib::Variant<guint64>::create(value));
	};
	auto set_trigger = [&](const sigrok::TriggerMatchType *type) {
		auto trigger = Session::sr_context->create_trigger("t");
		trigger->add_stage()->add_match(sr_dev->channels().at(0), type);
		session->set_trigger(trigger);
	};

	QTemporaryDir dir;
	BOOST_REQUIRE(dir.isValid());
	const QString file = dir.filePath("setup.pvs");

	set(sigrok::ConfigKey::SAMPLERATE, 5000000);
	set(sigrok::ConfigKey::LIMIT_SAMPLES, 20000);
	set_trigger(sigrok::TriggerMatchType::FALLING);
	{
		QSettings settings(file, QSettings::IniFormat);
		session->save_setup(settings);
	}

	set(sigrok::ConfigKey::SAMPLERATE, 200000);
	set(sigrok::ConfigKey::LIMIT_SAMPLES, 1000000);
	set_trigger(sigrok::TriggerMatchType::RISING);
	{
		QSettings settings(file, QSettings::IniFormat);
		session->restore_setup(settings, false);
	}

	BOOST_CHECK_EQUAL(device->read_config<uint64_t>(
		sigrok::ConfigKey::SAMPLERATE), 5000000u);
	BOOST_CHECK_EQUAL(device->read_config<uint64_t>(
		sigrok::ConfigKey::LIMIT_SAMPLES), 20000u);
	BOOST_REQUIRE(session->session()->trigger());
	BOOST_CHECK(session->session()->trigger()->stages().at(0)->matches().at(0)
		->type() == sigrok::TriggerMatchType::FALLING);

	// The toolbar doesn't set them back when it's used
	bar->update_sweep_selectors();
	BOOST_CHECK_EQUAL(device->read_config<uint64_t>(
		sigrok::ConfigKey::LIMIT_SAMPLES), 20000u);

	// Setups from before, without these settings, leave the device alone
	QSettings empty(dir.filePath("empty.pvs"), QSettings::IniFormat);
	session->restore_setup(empty, false);
	BOOST_CHECK_EQUAL(device->read_config<uint64_t>(
		sigrok::ConfigKey::SAMPLERATE), 5000000u);
	BOOST_CHECK(session->session()->trigger());

	session->deregister_view(view);
}

BOOST_AUTO_TEST_CASE(TriggerIsZeroTime)
{
	if (device->hardware_device()->driver()->name() != "demo")
		return;

	pv::GlobalSettings settings;
	const QVariant old = settings.value(
		pv::GlobalSettings::Key_View_TriggerIsZeroTime);
	settings.setValue(pv::GlobalSettings::Key_View_TriggerIsZeroTime, true);

	BOOST_REQUIRE(open_device());
	auto view = make_shared<pv::views::trace::View>(*session, true, nullptr);
	session->register_view(view);
	// As in MainWindow
	QObject::connect(session.get(), SIGNAL(trigger_event(int, util::Timestamp)),
		view.get(), SLOT(trigger_event(int, util::Timestamp)));

	const shared_ptr<sigrok::Device> sr_dev = device->device();
	for (auto& entry : sr_dev->channel_groups())
		if (entry.first == "Logic")
			entry.second->config_set(sigrok::ConfigKey::PATTERN_MODE,
				Glib::Variant<Glib::ustring>::create("random"));
	configure(100000);
	sr_dev->config_set(sigrok::ConfigKey::CAPTURE_RATIO,
		Glib::Variant<guint64>::create(20));
	auto trigger = Session::sr_context->create_trigger("t");
	trigger->add_stage()->add_match(sr_dev->channels().at(0),
		sigrok::TriggerMatchType::RISING);
	session->set_trigger(trigger);

	auto capture = [&]() {
		session->start_capture([](const QString) {});
		BOOST_REQUIRE(watch.wait_for([&]() {
			return Session::is_idle(session->get_capture_state()); }, 30000));
		watch.wait_for([]() { return false; }, 50);
		BOOST_REQUIRE(!session->get_triggers(0).empty());
	};

	for (int i = 0; i < 2; i++) {
		capture();
		BOOST_TEST_MESSAGE("TriggerIsZeroTime: trigger at "
			<< session->get_triggers(0).front() << " s");
		BOOST_CHECK_EQUAL(view->zero_offset(), -session->get_triggers(0).front());
	}

	// A zero point set by hand stays until it is reset
	view->set_zero_position(pv::util::Timestamp("0.001"));
	const pv::util::Timestamp by_hand = view->zero_offset();
	BOOST_CHECK_EQUAL(by_hand, pv::util::Timestamp("-0.001"));
	capture();
	BOOST_CHECK_EQUAL(view->zero_offset(), by_hand);
	view->reset_zero_position();
	BOOST_CHECK_EQUAL(view->zero_offset(), -session->get_triggers(0).front());

	session->deregister_view(view);
	settings.setValue(pv::GlobalSettings::Key_View_TriggerIsZeroTime, old);
}

BOOST_AUTO_TEST_CASE(RestoreWithoutWritableTempDir)
{
	QTemporaryFile file;
	BOOST_REQUIRE(file.open());
	QSettings settings(file.fileName(), QSettings::IniFormat);
	settings.setValue("device_type", "hardware");
	settings.beginGroup("device");
	for (const auto& entry : device_manager->get_device_info(device))
		settings.setValue(QString::fromStdString(entry.first),
			QString::fromStdString(entry.second));
	settings.endGroup();
	const QString first_channel = QString::fromStdString(
		device->device()->channels().front()->name());
	settings.setValue(first_channel + "/name", "kept-without-tmp");

	const QByteArray old_tmpdir = qgetenv("TMPDIR");
	qputenv("TMPDIR", "/nonexistent-pulseview-tmpdir");
	const bool tmp_broken = !QTemporaryFile().open();

	Session restored(*device_manager, "restored");
	bool done = false, ok = false;
	restored.restore_settings(settings, [&](bool r) { done = true; ok = r; });

	if (old_tmpdir.isNull())
		qunsetenv("TMPDIR");
	else
		qputenv("TMPDIR", old_tmpdir);

	BOOST_REQUIRE(tmp_broken);
	BOOST_REQUIRE(watch.wait_for([&]() { return done; }, 10000));
	BOOST_CHECK(ok);
	bool renamed = false;
	for (const auto& base : restored.signalbases())
		if (base->internal_name() == first_channel)
			renamed = (base->name() == "kept-without-tmp");
	BOOST_CHECK(renamed);
}

#ifdef ENABLE_DECODE
/**
 * A setup restored without its device creates signals while there is no
 * libsigrok session to take the trigger from (upstream issue #105).
 */
BOOST_AUTO_TEST_CASE(LogicSignalWithoutDevice)
{
	Session session(*device_manager, "no device");
	BOOST_REQUIRE(!session.session());

	pv::views::trace::LogicSignal signal(session,
		make_shared<pv::data::SignalBase>(nullptr,
			pv::data::SignalBase::LogicChannel));
	BOOST_CHECK(!session.session());
}
#endif

BOOST_AUTO_TEST_CASE(RestoreMissingDeviceReportsFailure)
{
	QTemporaryFile file;
	BOOST_REQUIRE(file.open());
	QSettings settings(file.fileName(), QSettings::IniFormat);
	settings.setValue("device_type", "hardware");
	settings.setValue("device/model", "no-such-model");

	Session restored(*device_manager, "restored");
	bool done = false, ok = true;
	restored.restore_settings(settings, [&](bool r) { done = true; ok = r; });
	BOOST_CHECK(done);
	BOOST_CHECK(!ok);
	BOOST_CHECK(!restored.device());
}

BOOST_AUTO_TEST_SUITE_END()

#ifdef ENABLE_DECODE
namespace {

struct DecodeFixture : public SessionFixture
{
	DecodeFixture()
	{
		static bool srd_ready = false;
		static QTemporaryDir extra_pd_dir;
		if (!srd_ready) {
			BOOST_REQUIRE(extra_pd_dir.isValid());
			const QString pd_dir = extra_pd_dir.filePath("fail_after_ann");
			BOOST_REQUIRE(QDir().mkpath(pd_dir));

			QFile init_py(pd_dir + "/__init__.py");
			BOOST_REQUIRE(init_py.open(QIODevice::WriteOnly));
			init_py.write("from .pd import Decoder\n");
			init_py.close();

			QFile pd_py(pd_dir + "/pd.py");
			BOOST_REQUIRE(pd_py.open(QIODevice::WriteOnly));
			pd_py.write(
				"import sigrokdecode as srd\n"
				"class Decoder(srd.Decoder):\n"
				"    api_version = 3\n"
				"    id = 'fail_after_ann'\n"
				"    name = 'FailAfterAnn'\n"
				"    longname = 'Fail After Annotation'\n"
				"    desc = 'Emits an annotation then raises an error.'\n"
				"    license = 'gplv2+'\n"
				"    inputs = ['logic']\n"
				"    outputs = []\n"
				"    tags = ['Util']\n"
				"    channels = ({'id': 'd0', 'name': 'D0', 'desc': 'D0'},)\n"
				"    annotations = (('a', 'A'),)\n"
				"    def reset(self):\n"
				"        pass\n"
				"    def start(self):\n"
				"        self.out_ann = self.register(srd.OUTPUT_ANN)\n"
				"    def decode(self):\n"
				"        self.wait({0: 'e'})\n"
				"        s0 = self.samplenum\n"
				"        self.wait({0: 'e'})\n"
				"        self.put(s0, self.samplenum, self.out_ann, [0, ['ok']])\n"
				"        self.wait({0: 'e'})\n"
				"        raise RuntimeError('boom')\n");
			pd_py.close();

			const QString pd2_dir = extra_pd_dir.filePath("shuffled_ann");
			BOOST_REQUIRE(QDir().mkpath(pd2_dir));
			QFile init2_py(pd2_dir + "/__init__.py");
			BOOST_REQUIRE(init2_py.open(QIODevice::WriteOnly));
			init2_py.write("from .pd import Decoder\n");
			init2_py.close();

			QFile pd2_py(pd2_dir + "/pd.py");
			BOOST_REQUIRE(pd2_py.open(QIODevice::WriteOnly));
			pd2_py.write(
				"import random\n"
				"import sigrokdecode as srd\n"
				"class Decoder(srd.Decoder):\n"
				"    api_version = 3\n"
				"    id = 'shuffled_ann'\n"
				"    name = 'ShuffledAnn'\n"
				"    longname = 'Shuffled annotations'\n"
				"    desc = 'Emits annotations out of order, and binary data.'\n"
				"    license = 'gplv2+'\n"
				"    inputs = ['logic']\n"
				"    outputs = []\n"
				"    tags = ['Util']\n"
				"    channels = ({'id': 'd0', 'name': 'D0', 'desc': 'D0'},)\n"
				"    options = ({'id': 'seed', 'desc': 'Seed', 'default': 1},)\n"
				"    annotations = (('a', 'A'), ('b', 'B'), ('c', 'C'))\n"
				"    annotation_rows = (('ra', 'RA', (0,)), ('rb', 'RB', (1, 2)))\n"
				"    binary = (('raw', 'Raw data'),)\n"
				"    def reset(self):\n"
				"        pass\n"
				"    def start(self):\n"
				"        self.out_ann = self.register(srd.OUTPUT_ANN)\n"
				"        self.out_bin = self.register(srd.OUTPUT_BINARY)\n"
				"    def decode(self):\n"
				"        rnd = random.Random(self.options['seed'])\n"
				"        for i in range(3000):\n"
				"            ss = rnd.randrange(700)\n"
				"            if rnd.random() < 0.7:\n"
				"                ss = i // 5\n"
				"            es = ss + rnd.randrange(1, 9)\n"
				"            cls = rnd.randrange(3)\n"
				"            self.put(ss, es, self.out_ann, [cls, ['%d/%d' % (cls, i)]])\n"
				"            self.put(ss, es, self.out_bin, [0, bytes([i & 255] * 4)])\n"
				"            if i % 500 == 499:\n"
				"                self.wait({'skip': 500})\n"
				"        while True:\n"
				"            self.wait({'skip': 1000})\n");
			pd2_py.close();

			BOOST_REQUIRE(srd_init(extra_pd_dir.path().toUtf8().constData()) == SRD_OK);
			srd_decoder_load_all();
			srd_ready = true;
		}
	}

	/// Adds an SPI decoder on the first logic channels.
	shared_ptr<pv::data::DecodeSignal> add_spi_decoder()
	{
		shared_ptr<pv::data::DecodeSignal> ds = session->add_decode_signal();
		ds->stack_decoder(srd_decoder_get_by_id("spi"), false);

		vector< shared_ptr<pv::data::SignalBase> > logic;
		for (auto& sb : session->signalbases())
			if (sb->type() == pv::data::SignalBase::LogicChannel)
				logic.push_back(sb);

		// clk, miso, mosi, cs#
		uint16_t i = 0;
		for (const auto& ch : ds->get_channels())
			if (i < 4 && i < logic.size()) {
				ds->assign_signal(ch.id, logic[i]);
				i++;
			}

		return ds;
	}

	/// Adds the decoder with this id on the first logic channel.
	shared_ptr<pv::data::DecodeSignal> add_decoder(const char *id)
	{
		const srd_decoder *dec = srd_decoder_get_by_id(id);
		BOOST_REQUIRE(dec);

		shared_ptr<pv::data::DecodeSignal> ds = session->add_decode_signal();
		ds->stack_decoder(dec, false);

		for (auto& sb : session->signalbases())
			if (sb->type() == pv::data::SignalBase::LogicChannel) {
				ds->assign_signal(0, sb);
				break;
			}

		return ds;
	}

	bool decode_done(shared_ptr<pv::data::DecodeSignal> ds, uint64_t n)
	{
		return (uint64_t)ds->get_decoded_sample_count(0, false) >= n;
	}
};

}  // namespace

BOOST_FIXTURE_TEST_SUITE(DecodeTest, DecodeFixture)

BOOST_AUTO_TEST_CASE(RestartWhileDecoding)
{
	if (device->hardware_device()->driver()->name() != "demo")
		return;

	const uint64_t n = 4000000;
	capture_random(n);

	shared_ptr<pv::data::DecodeSignal> ds = add_spi_decoder();

	qint64 max_restart_ms = 0;
	for (int i = 0; i < 5; i++) {
		ds->begin_decode();
		// Let it decode for a while, then restart while busy
		BOOST_REQUIRE(watch.wait_for([&]() {
			return ds->get_decoded_sample_count(0, false) > (int64_t)(n / 20); }, 60000));
		BOOST_REQUIRE(!decode_done(ds, n));

		QElapsedTimer t;
		t.start();
		ds->begin_decode();
		max_restart_ms = std::max(max_restart_ms, t.elapsed());
	}

	QElapsedTimer t;
	t.start();
	watch.reset();
	BOOST_REQUIRE(watch.wait_for([&]() { return decode_done(ds, n); }, 120000));

	uint64_t annotations = 0;
	for (const pv::data::decode::Row* row : ds->get_rows())
		annotations += ds->get_annotation_count(row, 0);

	BOOST_TEST_MESSAGE("RestartWhileDecoding: begin_decode() blocked up to "
		<< max_restart_ms << " ms; full decode of " << n << " samples took "
		<< t.elapsed() << " ms, " << annotations << " annotations, max GUI stall "
		<< watch.max_gap_ms() << " ms");
	BOOST_CHECK(annotations > 0);
	BOOST_CHECK(ds->get_error_message().isEmpty());
}

BOOST_AUTO_TEST_CASE(QueriesWhileDecoding)
{
	if (device->hardware_device()->driver()->name() != "demo")
		return;

	const uint64_t n = 4000000;
	capture_random(n);
	shared_ptr<pv::data::DecodeSignal> ds = add_spi_decoder();

	// Undisturbed decode for reference
	QElapsedTimer t;
	t.start();
	ds->begin_decode();
	BOOST_REQUIRE(watch.wait_for([&]() { return decode_done(ds, n); }, 120000));
	const qint64 quiet_ms = t.elapsed();

	// Decode again while the GUI thread queries like a repainting trace
	// view: decoded sample count, then a window's annotations of every row
	ds->begin_decode();
	t.restart();
	int64_t max_query_ns = 0, total_query_ns = 0, queries = 0, slow = 0;
	QElapsedTimer q;
	while (!decode_done(ds, n) && t.elapsed() < 120000) {
		q.start();
		const int64_t decoded = ds->get_decoded_sample_count(0, false);
		const uint64_t start = (decoded > 20000) ? decoded - 20000 : 0;
		for (const pv::data::decode::Row* row : ds->get_rows()) {
			std::deque<const pv::data::decode::Annotation*> anns;
			ds->get_annotation_subset(anns, row, 0, start, start + 20000);
		}
		const int64_t ns = q.nsecsElapsed();
		max_query_ns = std::max(max_query_ns, ns);
		slow += (ns > 1000000);
		total_query_ns += ns;
		if ((++queries % 64) == 0)
			QApplication::processEvents();
	}
	const qint64 busy_ms = t.elapsed();
	BOOST_REQUIRE(decode_done(ds, n));

	BOOST_TEST_MESSAGE("QueriesWhileDecoding: decode " << quiet_ms << " ms quiet, "
		<< busy_ms << " ms with " << queries << " GUI queries; query max "
		<< max_query_ns / 1000 << " us, mean " << total_query_ns / std::max<int64_t>(queries, 1)
		<< " ns, " << slow << " over 1 ms");
	BOOST_CHECK(ds->get_error_message().isEmpty());
}

BOOST_AUTO_TEST_CASE(ErrorPreservesAnnotations)
{
	if (device->hardware_device()->driver()->name() != "demo")
		return;

	capture_random(10000);

	shared_ptr<pv::data::DecodeSignal> ds = add_decoder("fail_after_ann");

	ds->begin_decode();
	BOOST_REQUIRE(watch.wait_for([&]() {
		return !ds->get_error_message().isEmpty(); }, 10000));

	uint64_t annotations = 0;
	for (const pv::data::decode::Row* row : ds->get_rows())
		annotations += ds->get_annotation_count(row, 0);
	BOOST_TEST_MESSAGE("ErrorPreservesAnnotations: " << annotations
		<< " annotations kept before error: " << ds->get_error_message().toStdString());
	BOOST_CHECK_EQUAL(annotations, 1u);
}

BOOST_AUTO_TEST_CASE(AnnotationOrder)
{
	if (device->hardware_device()->driver()->name() != "demo")
		return;

	capture_random(10000);

	shared_ptr<pv::data::DecodeSignal> ds = add_decoder("shuffled_ann");

	for (int seed = 1; seed <= 5; seed++) {
		ds->decoder_stack().front()->set_option("seed",
			g_variant_new_int64(seed));
		ds->begin_decode();
		BOOST_REQUIRE(watch.wait_for([&]() { return decode_done(ds, 10000); }, 30000));

		std::set<const pv::data::decode::Annotation*> in_rows;
		for (const pv::data::decode::Row* row : ds->get_rows()) {
			std::deque<const pv::data::decode::Annotation*> anns;
			ds->get_annotation_subset(anns, row, 0, 0, 10000);
			in_rows.insert(anns.begin(), anns.end());
		}
		BOOST_CHECK_EQUAL(in_rows.size(), 3000u);

		// Every annotation is listed once, sorted by start and length
		const auto* all = ds->get_all_annotations_by_segment(0);
		BOOST_REQUIRE(all);
		BOOST_CHECK_EQUAL(all->size(), 3000u);
		const std::set<const pv::data::decode::Annotation*> listed(
			all->begin(), all->end());
		BOOST_CHECK(listed == in_rows);
		if (listed != in_rows)
			continue;

		size_t unsorted = 0;
		for (size_t i = 1; i < all->size(); i++) {
			const auto *a = (*all)[i - 1], *b = (*all)[i];
			if ((a->start_sample() > b->start_sample()) ||
				((a->start_sample() == b->start_sample()) &&
					(a->length() < b->length())))
				unsorted++;
		}
		BOOST_CHECK_EQUAL(unsorted, 0u);
	}
}

BOOST_AUTO_TEST_CASE(BinaryViewWhileDecoding)
{
	if (device->hardware_device()->driver()->name() != "demo")
		return;

	capture_random(10000);

	QMainWindow window;
	auto view = make_shared<pv::views::decoder_binary::View>(*session, false, &window);
	session->register_view(view);
	view->setParent(nullptr);
	view->resize(800, 600);
	view->show();

	shared_ptr<pv::data::DecodeSignal> ds = add_decoder("shuffled_ann");
	ds->begin_decode();
	BOOST_REQUIRE(watch.wait_for([&]() { return decode_done(ds, 10000); }, 30000));

	QComboBox *decoders = window.findChildren<QComboBox*>().front();
	BOOST_REQUIRE(decoders->count() > 0);
	watch.wait_for([]() { return false; }, 300);
	const QImage first = view->grab().toImage();

	// Paint it at any time while the decoder starts over
	for (int i = 0; i < 20; i++) {
		ds->begin_decode();
		for (int k = 0; k < 5; k++) {
			view->grab();
			watch.wait_for([]() { return false; }, i % 4);
		}
	}
	BOOST_REQUIRE(watch.wait_for([&]() { return decode_done(ds, 10000); }, 30000));
	watch.wait_for([]() { return false; }, 300);

	// The same data must be shown the same way
	BOOST_CHECK(view->grab().toImage() == first);
	const QString out = qEnvironmentVariable("PV_TEST_IMAGE_DIR");
	if (!out.isEmpty())
		first.save(out + "/binary.png");

	std::vector<uint8_t> data;
	ds->get_merged_binary_data_chunks_by_offset(0,
		ds->decoder_stack().front().get(), 0, 0, 1000000, &data);
	BOOST_CHECK_EQUAL(data.size(), 12000u);

	session->deregister_view(view);
}

BOOST_AUTO_TEST_SUITE_END()

/*
 * Paint cost of the trace view, to decide whether hardware-accelerated
 * rendering is worth it. Reports only; the numbers depend on the host.
 */
BOOST_FIXTURE_TEST_SUITE(RenderTest, DecodeFixture)

BOOST_AUTO_TEST_CASE(PaintCost)
{
	if (device->hardware_device()->driver()->name() != "demo")
		return;

	auto view = make_shared<pv::views::trace::View>(*session, true, nullptr);
	session->register_view(view);
	view->resize(1920, 1080);
	view->show();

	const char *env_n = getenv("PV_TEST_RENDER_SAMPLES");
	const uint64_t n = (env_n && *env_n) ? strtoull(env_n, nullptr, 0) : 10000000;
	capture_random(n);

	auto measure = [&](const char *label) {
		// Let pending layout and update events settle first
		watch.wait_for([]() { return false; }, 200);
		const int frames = 10;
		qint64 total = 0, worst = 0;
		for (int i = 0; i < frames; i++) {
			QElapsedTimer t;
			t.start();
			view->grab();
			const qint64 ns = t.nsecsElapsed();
			total += ns;
			worst = std::max(worst, ns);
		}
		BOOST_TEST_MESSAGE("PaintCost " << n << " samples, " << label << ": mean "
			<< total / frames / 1000 << " us, max " << worst / 1000 << " us per 1920x1080 frame");
	};

	view->zoom_fit(false);
	measure("logic+analog, zoom fit");
	view->zoom(20);
	measure("logic+analog, zoomed in");

	shared_ptr<pv::data::DecodeSignal> ds = add_spi_decoder();
	ds->begin_decode();
	BOOST_REQUIRE(watch.wait_for([&]() { return decode_done(ds, n); }, 300000));

	view->zoom_fit(false);
	measure("logic+analog+SPI, zoom fit");
	view->zoom(20);
	measure("logic+analog+SPI, zoomed in");

	view->hide();
	session->deregister_view(view);
	view.reset();
}

/*
 * Hover measurements and the overview minimap (from PulseView2): the hover
 * HUD is drawn when the mouse is over a logic trace, both can be turned off
 * in the settings, and their paint cost. Set PV_TEST_SHOT_DIR to save
 * screenshots.
 */
BOOST_AUTO_TEST_CASE(HoverAndOverview)
{
	using pv::GlobalSettings;
	using pv::views::trace::LogicSignal;

	if (device->hardware_device()->driver()->name() != "demo")
		return;

	GlobalSettings settings;
	settings.setValue(GlobalSettings::Key_View_HoverMeasurements, true);
	settings.setValue(GlobalSettings::Key_View_ShowOverviewMinimap, true);

	auto view = make_shared<pv::views::trace::View>(*session, true, nullptr);
	session->register_view(view);
	view->resize(1600, 900);
	view->show();

	const char *env_n = getenv("PV_TEST_RENDER_SAMPLES");
	const uint64_t n = (env_n && *env_n) ? strtoull(env_n, nullptr, 0) : 10000000;
	capture_random(n);
	watch.wait_for([]() { return false; }, 200);

	auto find_child = [&](const char *cls) -> QWidget* {
		for (QWidget *w : view->findChildren<QWidget*>())
			if (QString(w->metaObject()->className()).endsWith(cls))
				return w;
		return nullptr;
	};
	QWidget *viewport = find_child("::Viewport");
	BOOST_REQUIRE(viewport);
	// The first logic channel (analog signals are LogicSignals too)
	shared_ptr<LogicSignal> d0;
	for (const shared_ptr<LogicSignal> &sig : view->list_by_type<LogicSignal>())
		if (sig->base()->name() == "D0")
			d0 = sig;
	BOOST_REQUIRE(d0);

	const char *shot_dir = getenv("PV_TEST_SHOT_DIR");
	auto shot = [&](QWidget *w, const char *name) {
		const QImage img = w->grab().toImage();
		if (shot_dir && *shot_dir)
			img.save(QString("%1/%2.png").arg(shot_dir, name));
		return img;
	};
	auto paint_us = [&](QWidget *w) {
		qint64 best = std::numeric_limits<qint64>::max();
		for (int i = 0; i < 5; i++) {
			QElapsedTimer t;
			t.start();
			w->grab();
			best = std::min(best, t.nsecsElapsed());
		}
		return best / 1000;
	};

	// Zoom in so that single pulses are a few pixels wide, then hover over
	// the middle of the first logic trace
	view->zoom_fit(false);
	view->zoom(30);
	watch.wait_for([]() { return false; }, 100);
	const QPoint pos(viewport->width() / 2, d0->get_visual_y());
	QMouseEvent move(QEvent::MouseMove, QPointF(pos), QPointF(viewport->mapToGlobal(pos)),
		Qt::NoButton, Qt::NoButton, Qt::NoModifier);
	QApplication::sendEvent(viewport, &move);

	const QImage with_hover = shot(viewport, "hover-on");
	const qint64 hover_us = paint_us(viewport);
	settings.setValue(GlobalSettings::Key_View_HoverMeasurements, false);
	const QImage without_hover = shot(viewport, "hover-off");
	const qint64 plain_us = paint_us(viewport);
	BOOST_CHECK(with_hover != without_hover);
	BOOST_TEST_MESSAGE("HoverAndOverview: viewport paint " << plain_us << " us, with hover "
		<< hover_us << " us (" << n << " samples)");
	settings.setValue(GlobalSettings::Key_View_HoverMeasurements, true);

	// Minimap: visible by default, follows the setting; also verify that
	// hovering while zoomed out over the whole capture does not scan all edges
	view->zoom_fit(false);
	watch.wait_for([]() { return false; }, 100);
	const QPoint far_pos(viewport->width() * 3 / 4, d0->get_visual_y());
	QMouseEvent far_move(QEvent::MouseMove, QPointF(far_pos),
		QPointF(viewport->mapToGlobal(far_pos)),
		Qt::NoButton, Qt::NoButton, Qt::NoModifier);
	QApplication::sendEvent(viewport, &far_move);
	const qint64 zoomed_out_hover_us = paint_us(viewport);
	BOOST_TEST_MESSAGE("HoverAndOverview: zoomed-out viewport paint with hover "
		<< zoomed_out_hover_us << " us (" << n << " samples)");
	BOOST_CHECK(zoomed_out_hover_us < 20000);

	QWidget *minimap = find_child("::OverviewMinimap");
	BOOST_REQUIRE(minimap);
	BOOST_CHECK(minimap->isVisible());
	shot(view.get(), "view-with-overview");
	const qint64 minimap_us = paint_us(minimap);
	BOOST_TEST_MESSAGE("HoverAndOverview: overview paint " << minimap_us << " us at "
		<< minimap->width() << "x" << minimap->height());
	settings.setValue(GlobalSettings::Key_View_ShowOverviewMinimap, false);
	BOOST_CHECK(!minimap->isVisible());
	settings.setValue(GlobalSettings::Key_View_ShowOverviewMinimap, true);
	BOOST_CHECK(minimap->isVisible());

	view->hide();
	session->deregister_view(view);
	view.reset();
}

BOOST_AUTO_TEST_SUITE_END()
#endif
