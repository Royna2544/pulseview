/*
 * This file is part of the PulseView project.
 *
 * Copyright (C) 2012 Joel Holdsworth <joel@airwebreathe.org.uk>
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

#define BOOST_TEST_MAIN
#include "test/test.hpp"
#include <boost/test/unit_test.hpp>

#include <QApplication>

#include <libsigrokcxx/libsigrokcxx.hpp>

#include "pv/logging.hpp"
#include "pv/session.hpp"

using std::ostream;

std::shared_ptr<sigrok::Context> test_context()
{
	static int argc = 1;
	static char arg0[] = "pulseview-test";
	static char *argv[] = { arg0, nullptr };

	if (!QApplication::instance()) {
		qputenv("QT_QPA_PLATFORM", "offscreen");
		new QApplication(argc, argv);
	}
	if (!pv::Session::sr_context) {
		// Install the libsigrok log handler, as main() does.
		pv::logging.init();
		pv::Session::sr_context = sigrok::Context::create();
	}
	return pv::Session::sr_context;
}

ostream& operator<<(ostream& stream, const QString& str)
{
	return stream << str.toUtf8().data();
}
