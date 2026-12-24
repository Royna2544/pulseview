/*
 * This file is part of the PulseView project.
 *
 * Copyright (C) 2012-14 Joel Holdsworth <joel@airwebreathe.org.uk>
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

#ifndef PULSEVIEW_PV_SESSION_HPP
#define PULSEVIEW_PV_SESSION_HPP

#include <atomic>
#ifdef ENABLE_FLOW
#include <condition_variable>
#endif

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <glibmm/datetime.h>

#include <QObject>
#include <QSettings>
#include <QTimer>
#include <QString>
#include <QElapsedTimer>

#ifdef ENABLE_FLOW
#include <gstreamermm.h>
#include <libsigrokflow/libsigrokflow.hpp>
#endif

#include "devicethread.hpp"
#include "metadata_obj.hpp"
#include "util.hpp"
#include "views/viewbase.hpp"

using std::atomic;
using std::deque;
using std::function;
using std::map;
using std::mutex;
using std::recursive_mutex;
using std::shared_ptr;
using std::string;
using std::unique_ptr;
using std::unordered_set;

#ifdef ENABLE_FLOW
using Glib::RefPtr;
using Gst::AppSink;
using Gst::Element;
using Gst::Pipeline;
#endif

struct srd_decoder;
struct srd_channel;

namespace sigrok {
class Analog;
class ConnectionState;
class Channel;
class Device;
class InputFormat;
class Logic;
class Meta;
class Option;
class OutputFormat;
class Packet;
class Session;
class Trigger;
}  // namespace sigrok

using sigrok::Option;

namespace pv {

class DeviceManager;

namespace data {
class Analog;
class AnalogSegment;
class DecodeSignal;
class Logic;
class LogicSegment;
class SignalBase;
class SignalData;
class SignalGroup;
}

namespace devices {
class Device;
}

namespace toolbars {
class MainBar;
}

namespace views {
class ViewBase;
}

using pv::views::ViewType;

class Session : public QObject
{
	Q_OBJECT

public:
	enum capture_state {
		Stopped,          ///< Idle, the last acquisition (if any) ended normally
		Starting,         ///< Acquisition requested, device is being started
		AwaitingTrigger,  ///< Device is running and waiting for the trigger
		Running,          ///< Device is running and delivering data
		Stopping,         ///< Stop requested, waiting for the device to stop
		Failed            ///< Idle, the last acquisition ended with an error
	};

	/// Whether no acquisition is active in the given state.
	static bool is_idle(int state);

	/// Whether the device is acquiring (waiting for a trigger or running).
	static bool is_acquiring(int state);

	/// Whether the hardware device is still connected.
	enum device_connection {
		DeviceConnected,     ///< Connected, or the state is not known
		DeviceDisconnected,  ///< Disconnected, nothing is at its port
		DeviceReturned       ///< Connected again, Run opens it again
	};

	static shared_ptr<sigrok::Context> sr_context;

public:
	Session(DeviceManager &device_manager, QString name);

	~Session();

	DeviceManager& device_manager();

	const DeviceManager& device_manager() const;

	shared_ptr<sigrok::Session> session() const;
	void set_trigger(shared_ptr<sigrok::Trigger> trigger);

	shared_ptr<devices::Device> device() const;

	QString name() const;
	void set_name(QString name);

	QString save_path() const;
	void set_save_path(QString path);

	const vector< shared_ptr<views::ViewBase> > views() const;

	shared_ptr<views::ViewBase> main_view() const;
	shared_ptr<pv::toolbars::MainBar> main_bar() const;
	void set_main_bar(shared_ptr<pv::toolbars::MainBar> main_bar);

	/**
	 * Indicates whether the captured data was saved to disk already or not
	 */
	bool data_saved() const;

	void save_setup(QSettings &settings) const;
	void save_settings(QSettings &settings) const;
	/**
	 * Restores channels, generated and decode signals, markers and, if
	 * restore_views is true, the views from settings written by
	 * save_setup().
	 */
	void restore_setup(QSettings &settings, bool restore_views = true);

	/**
	 * Restores the device, setup and (for files) the data of a saved
	 * session. Opening and loading run asynchronously; on_done is called on
	 * the GUI thread once the session is idle again, with false if the
	 * device could not be found or opened.
	 */
	void restore_settings(QSettings &settings,
		function<void (bool)> on_done = nullptr);

	/**
	 * Attempts to set device instance, may fall back to demo if needed
	 */
	void select_device(shared_ptr<devices::Device> device);

	/**
	 * Sets device instance that will be used in the next capture session.
	 *
	 * The device is opened asynchronously. When a capture is active it is
	 * stopped first. on_ready is called on the GUI thread once the device
	 * is open and its signals exist (true), or opening failed (false).
	 */
	void set_device(shared_ptr<devices::Device> device,
		function<void (bool)> on_ready = nullptr);
	void set_default_device();
	bool using_file_device() const;

	/// Whether a device is currently being opened or looked up again.
	bool device_opening() const;

	/// Connection state of the hardware device, polled while idle.
	device_connection get_device_connection() const;

	/// The error the last failed acquisition or device open ended with.
	QString last_error() const;

	void load_init_file(const string &file_name, const string &format,
		const string &setup_file_name);

	void load_file(QString file_name, QString setup_file_name = QString(),
		shared_ptr<sigrok::InputFormat> format = nullptr,
		const map<string, Glib::VariantBase> &options =
			map<string, Glib::VariantBase>());

	capture_state get_capture_state() const;
	void start_capture(function<void (const QString)> error_handler);
	void stop_capture();

	/**
	 * Runs fn on the GUI thread once no acquisition is active and no
	 * device is being opened, immediately if that is the case already.
	 */
	void when_idle(function<void ()> fn);

	double get_samplerate() const;
	Glib::DateTime get_acquisition_start_time() const;

	uint32_t get_highest_segment_id() const;
	uint64_t get_segment_sample_count(uint32_t segment_id) const;

	vector<util::Timestamp> get_triggers(uint32_t segment_id) const;

	void register_view(shared_ptr<views::ViewBase> view);
	void deregister_view(shared_ptr<views::ViewBase> view);
	bool has_view(shared_ptr<views::ViewBase> view);

	const vector< shared_ptr<data::SignalBase> > signalbases() const;
	uint32_t get_signal_count(data::SignalBase::ChannelType type) const;
	uint32_t get_next_signal_index(data::SignalBase::ChannelType type);

	void add_generated_signal(shared_ptr<data::SignalBase> signal);
	void remove_generated_signal(shared_ptr<data::SignalBase> signal);

#ifdef ENABLE_DECODE
	shared_ptr<data::DecodeSignal> add_decode_signal();

	void remove_decode_signal(shared_ptr<data::DecodeSignal> signal);
#endif

	bool all_segments_complete(uint32_t segment_id) const;

	MetadataObjManager* metadata_obj_manager();

private:
	void set_capture_state(capture_state state);
	bool change_capture_state(capture_state from, capture_state to);

	void run_idle_actions();

	void do_set_device(shared_ptr<devices::Device> device,
		function<void (bool)> on_ready);
	void on_device_opened(shared_ptr<devices::Device> device,
		QString error, function<void (bool)> on_ready);
	void on_acquisition_finished(QString error,
		function<void (const QString)> error_handler,
		const sigrok::ConnectionState *connection, bool restart);

	void check_device_connection();
	void set_device_connection(const sigrok::ConnectionState *state);
	void reconnect_device(function<void (bool)> on_ready);

	void update_signals();

	shared_ptr<data::SignalBase> signalbase_from_channel(
		shared_ptr<sigrok::Channel> channel) const;

	static map<string, Glib::VariantBase> input_format_options(
		vector<string> user_spec,
		map<string, shared_ptr<Option>> fmt_opts);

	void acquisition_proc(shared_ptr<devices::Device> device,
		function<void (const QString)> error_handler);

	void free_unused_memory();

	void signal_new_segment();
	void signal_segment_completed();

#ifdef ENABLE_FLOW
	bool on_gst_bus_message(const Glib::RefPtr<Gst::Bus>& bus, const Glib::RefPtr<Gst::Message>& message);

	Gst::FlowReturn on_gst_new_sample();
#endif

	void feed_in_header();
	void feed_in_meta(shared_ptr<sigrok::Meta> meta);
	void feed_in_trigger();
	void feed_in_frame_begin();
	void feed_in_frame_end();
	void feed_in_logic(shared_ptr<sigrok::Logic> logic);
	void feed_in_analog(shared_ptr<sigrok::Analog> analog);

	void data_feed_in(shared_ptr<sigrok::Device> device,
		shared_ptr<sigrok::Packet> packet);

Q_SIGNALS:
	void capture_state_changed(int state);
	void device_changed();
	void device_connection_changed(int state);

	void signals_changed();

	void name_changed();

	void trigger_event(int segment_id, util::Timestamp location);
	void trigger_changed();

	void new_segment(int new_segment_id);
	void segment_completed(int segment_id);

	void data_received();

	void add_view(ViewType type, Session *session);
	void session_error_raised(const QString text, const QString info_text);

public Q_SLOTS:
	void on_data_saved();

#ifdef ENABLE_DECODE
	void on_new_decoders_selected(vector<const srd_decoder*> decoders);
#endif

private:
	void save_acquisition_settings(QSettings &settings) const;
	void restore_acquisition_settings(QSettings &settings);

	atomic<bool> shutting_down_;

	DeviceManager &device_manager_;
	shared_ptr<devices::Device> device_;
	QString default_name_, name_, save_path_;

	vector< shared_ptr<views::ViewBase> > views_;
	shared_ptr<pv::views::ViewBase> main_view_;

	shared_ptr<pv::toolbars::MainBar> main_bar_;

	mutable mutex sampling_mutex_; //!< Protects access to capture_state_
	capture_state capture_state_;

	/// Runs device open/close and acquisitions, see DeviceThread.
	unique_ptr<DeviceThread> device_thread_;
	shared_ptr<devices::Device> opening_device_;
	bool reconnecting_;

	/// Polls the connection state of the hardware device while idle
	QTimer connection_timer_;
	device_connection device_connection_;
	bool connection_check_pending_;
	deque< function<void ()> > idle_actions_;
	QString last_error_;

	vector< shared_ptr<data::SignalBase> > signalbases_;
	unordered_set< shared_ptr<data::SignalData> > all_signal_data_;
	deque<data::SignalGroup*> signal_groups_;
	map<uint8_t, uint32_t> next_index_list_; // signal type -> index counter

	/// trigger_list_ contains pairs of <segment_id, timestamp> values
	vector< std::pair<uint32_t, util::Timestamp> > trigger_list_;
	mutable mutex trigger_mutex_;  ///< Protects trigger_list_

	mutable recursive_mutex data_mutex_;
	shared_ptr<data::Logic> logic_data_;
	uint64_t cur_samplerate_;
	shared_ptr<data::LogicSegment> cur_logic_segment_;
	map< shared_ptr<sigrok::Channel>, shared_ptr<data::AnalogSegment> >
		cur_analog_segments_;
	int32_t highest_segment_id_;
	vector<uint64_t> segment_sample_count_;

	bool out_of_memory_;
	bool data_saved_;
	bool frame_began_;

	QElapsedTimer acq_time_;
	Glib::DateTime acq_start_time_;

	MetadataObjManager metadata_obj_manager_;

#ifdef ENABLE_FLOW
	RefPtr<Pipeline> pipeline_;
	RefPtr<Element> source_;
	RefPtr<AppSink> sink_;

	mutable mutex pipeline_done_mutex_;
	mutable condition_variable pipeline_done_cond_;
	atomic<bool> pipeline_done_interrupt_;
#endif
};

} // namespace pv

#endif // PULSEVIEW_PV_SESSION_HPP
