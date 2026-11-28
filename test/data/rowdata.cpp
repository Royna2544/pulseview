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

#ifdef ENABLE_DECODE

#include <libsigrokdecode/libsigrokdecode.h> /* First, so we avoid a _POSIX_C_SOURCE warning. */

#include <chrono>
#include <cstring>
#include <deque>
#include <memory>
#include <random>

#include <boost/test/unit_test.hpp>

#include "pv/data/decode/annotation.hpp"
#include "pv/data/decode/decoder.hpp"
#include "pv/data/decode/row.hpp"
#include "pv/data/decode/rowdata.hpp"

using std::deque;
using std::unique_ptr;

using pv::data::decode::Annotation;
using pv::data::decode::Decoder;
using pv::data::decode::RowData;

namespace {

/*
 * A decoder description with two annotation classes and no annotation rows,
 * so that Decoder creates its fallback row that holds both classes.
 */
struct FakeDecoder
{
	FakeDecoder()
	{
		memset(&srd_dec, 0, sizeof(srd_dec));
		srd_dec.annotations = g_slist_append(nullptr, class0);
		srd_dec.annotations = g_slist_append(srd_dec.annotations, class1);
		decoder.reset(new Decoder(&srd_dec, 0));
		row_data.reset(new RowData(decoder->get_rows().front()));
	}

	~FakeDecoder()
	{
		row_data.reset();
		decoder.reset();
		g_slist_free(srd_dec.annotations);
	}

	void add(uint64_t start, uint64_t end, int ann_class)
	{
		srd_proto_data_annotation pda = { ann_class, texts };
		srd_proto_data pdata = { start, end, nullptr, &pda };
		row_data->emplace_annotation(&pdata);
	}

	// What the index-less implementation returned
	deque<const Annotation*> brute_force(uint64_t start, uint64_t end,
		bool class1_visible) const
	{
		deque<const Annotation*> result;
		for (const Annotation& a : row_data->annotations())
			if ((a.end_sample() > start) && (a.start_sample() <= end) &&
				(class1_visible || a.ann_class_id() != 1))
				result.push_back(&a);
		return result;
	}

	char name0[2] = "a", desc0[2] = "A", name1[2] = "b", desc1[2] = "B";
	char *class0[2] = { name0, desc0 }, *class1[2] = { name1, desc1 };
	char text[2] = "x";
	char *texts[2] = { text, nullptr };

	srd_decoder srd_dec;
	unique_ptr<Decoder> decoder;
	unique_ptr<RowData> row_data;
};

/*
 * Annotations as a decoder emits them: mostly in start order, sometimes one
 * that started earlier (e.g. an outer annotation ending after its parts),
 * now and then a long one.
 */
void fill(FakeDecoder &f, std::mt19937_64 &rng, size_t count)
{
	uint64_t pos = 0;
	for (size_t i = 0; i < count; i++) {
		pos += rng() % 100;
		uint64_t start = pos, len = 1 + rng() % 50;
		const unsigned kind = rng() % 100;
		if (kind < 5 && pos > 2000)
			start = pos - rng() % 2000;
		else if (kind == 5)
			len = 1 + rng() % 100000;
		f.add(start, start + len, rng() % 2);
	}
}

}  // namespace

BOOST_AUTO_TEST_SUITE(RowDataTest)

BOOST_AUTO_TEST_CASE(SubsetMatchesBruteForce)
{
	FakeDecoder f;
	std::mt19937_64 rng(1);
	fill(f, rng, 20000);

	const uint64_t max_sample = f.row_data->get_max_sample();
	BOOST_REQUIRE_EQUAL(f.row_data->get_annotation_count(), 20000u);

	for (int visible = 1; visible >= 0; visible--) {
		f.decoder->get_ann_class_by_id(1)->set_visible(visible);
		for (int q = 0; q < 2000; q++) {
			uint64_t start = rng() % (max_sample + 100);
			uint64_t end = start + rng() % ((q % 10 == 0) ? max_sample : 5000);
			if (q == 0) {
				start = 0;
				end = max_sample;
			}

			deque<const Annotation*> got;
			f.row_data->get_annotation_subset(got, start, end);
			BOOST_REQUIRE(got == f.brute_force(start, end, visible));
		}
	}
}

BOOST_AUTO_TEST_CASE(EmptyAndOutOfRange)
{
	FakeDecoder f;
	deque<const Annotation*> got;
	f.row_data->get_annotation_subset(got, 0, 1000);
	BOOST_CHECK(got.empty());

	f.add(100, 200, 0);
	f.add(50, 60, 0);  // Inserted before the first one
	f.row_data->get_annotation_subset(got, 300, 400);
	BOOST_CHECK(got.empty());
	f.row_data->get_annotation_subset(got, 200, 200);  // End is exclusive
	BOOST_CHECK(got.empty());
	f.row_data->get_annotation_subset(got, 0, 50);  // Start is inclusive
	BOOST_REQUIRE_EQUAL(got.size(), 1u);
	BOOST_CHECK_EQUAL(got[0]->start_sample(), 50u);
}

BOOST_AUTO_TEST_CASE(NarrowWindowCost)
{
	FakeDecoder f;
	std::mt19937_64 rng(2);
	fill(f, rng, 1000000);
	const uint64_t max_sample = f.row_data->get_max_sample();

	const int queries = 200;
	size_t found = 0;
	auto t0 = std::chrono::steady_clock::now();
	for (int q = 0; q < queries; q++) {
		deque<const Annotation*> got;
		const uint64_t start = rng() % max_sample;
		f.row_data->get_annotation_subset(got, start, start + 10000);
		found += got.size();
	}
	auto t1 = std::chrono::steady_clock::now();
	for (int q = 0; q < queries; q++) {
		const uint64_t start = rng() % max_sample;
		found += f.brute_force(start, start + 10000, true).size();
	}
	auto t2 = std::chrono::steady_clock::now();

	BOOST_CHECK(found > 0);

	using us = std::chrono::microseconds;
	BOOST_TEST_MESSAGE("NarrowWindowCost: 1M annotations, 10k-sample window: indexed "
		<< std::chrono::duration_cast<us>(t1 - t0).count() / queries << " us, linear "
		<< std::chrono::duration_cast<us>(t2 - t1).count() / queries << " us per query ("
		<< found << " found)");
}

BOOST_AUTO_TEST_SUITE_END()

#endif
