/*
 * This file is part of the PulseView project.
 *
 * Copyright (C) 2014 Joel Holdsworth <joel@airwebreathe.org.uk>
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

#ifndef PULSEVIEW_PV_DATA_DECODE_ROWDATA_HPP
#define PULSEVIEW_PV_DATA_DECODE_ROWDATA_HPP

#include <deque>
#include <unordered_map>
#include <vector>

#include <QtGlobal>
#include <QHash>
#include <QString>

#include <libsigrokdecode/libsigrokdecode.h>

#include <pv/data/decode/annotation.hpp>

using std::deque;
using std::unordered_map;

#if QT_VERSION < QT_VERSION_CHECK(5, 14, 0)
namespace std {
	template<> struct hash<QString> {
		std::size_t operator()(const QString& s) const noexcept {
			return (size_t) qHash(s);
		}
	};
}
#endif

namespace pv {
namespace data {
namespace decode {

class Row;

/**
 * What DecodeTrace draws: one annotation (count == 1), or a run of count
 * annotations that is drawn as one block at the requested zoom level. All
 * annotations of a run are shorter than a pixel and each one ends less than
 * a pixel from the end of the one before, so the trace would merge them into
 * a block when drawing them one by one, too.
 */
struct AnnotationBlock
{
	const Annotation* first;
	uint64_t start_sample;  ///< Start of the first annotation
	uint64_t first_end;     ///< End of the first annotation
	uint64_t last_end;      ///< End of the last annotation
	size_t count;
	uint32_t first_class;
	bool uniform_class;     ///< All annotations have class first_class
};

class RowData
{
public:
	RowData(Row* row);

	const Row* row() const;

	uint64_t get_max_sample() const;

	uint64_t get_annotation_count() const;

	/**
	 * Appends the annotations that overlap the given sample range
	 * (end_sample > start_sample and start_sample <= end_sample), sorted by
	 * start sample. Only the annotations whose start lies in the range or
	 * that belong to an index block reaching into it are visited.
	 */
	void get_annotation_subset(deque<const pv::data::decode::Annotation*> &dest,
		uint64_t start_sample, uint64_t end_sample) const;

	/**
	 * Appends what to draw for the given sample range at samples_per_pixel.
	 * When zoomed out far enough and no annotation class is hidden, runs of
	 * annotations come from precomputed levels instead of being visited one
	 * by one; blocks may then reach past the range on either side.
	 */
	void get_annotation_blocks(vector<AnnotationBlock> &dest,
		uint64_t start_sample, uint64_t end_sample,
		double samples_per_pixel) const;

	const deque<Annotation>& annotations() const;

	const Annotation* emplace_annotation(srd_proto_data *pdata);

	/**
	 * Returns the stored copy of a NULL-terminated list of annotation texts.
	 * Only called by the decode thread; the returned storage stays valid
	 * and unchanged for the lifetime of this object, so it can be called
	 * without holding the lock that protects the annotations.
	 */
	const vector<QString>* intern_texts(const char* const* ann_texts);

	/// Inserts an annotation, keeping the list sorted by start sample.
	const Annotation* emplace_annotation(uint64_t start_sample,
		uint64_t end_sample, const vector<QString>* texts,
		uint32_t ann_class_id);

private:
	/// Updates the index for the annotations from position pos onwards.
	void update_index(size_t pos);

	/// Classes are not filtered; returns false if some class is hidden.
	bool all_classes_visible() const;

	struct Span {
		uint64_t start_sample, first_end, last_end, max_end;
		size_t first, count;
		uint32_t first_class;
		bool uniform_class;
		bool joinable;  ///< All annotations are shorter than the level's gap
	};

	/**
	 * Runs of annotations for zoom levels of at least gap samples per pixel:
	 * a run only holds annotations shorter than gap whose ends are less
	 * than gap apart. built is the number of annotations covered so far.
	 */
	struct SpanLevel {
		uint64_t gap = 0;
		vector<Span> spans;
		size_t built = 0;
		bool useless = false;  ///< Did not reduce the count enough, not kept
	};

	SpanLevel* span_level(double samples_per_pixel) const;
	void extend_span_level(SpanLevel &level) const;
	/// Drops the runs that contain annotations from position pos onwards.
	void truncate_span_levels(size_t pos);

private:
	/// Number of annotations covered by one entry of block_max_end_
	static const size_t IndexBlockSize;

	deque<Annotation> annotations_;

	// block_max_end_[b] is the largest end sample of the annotations
	// [0, (b + 1) * IndexBlockSize). It never decreases, so a binary search
	// finds the first block that can contain an annotation ending after a
	// given sample, while annotations_ itself is sorted by start sample.
	vector<uint64_t> block_max_end_;

	// Level k (k >= 1) at index k - 1 has a gap of 4^k samples. Built on
	// first use by the GUI thread, under the same lock as the annotations.
	mutable vector<SpanLevel> span_levels_;
	unordered_map<QString, vector<QString> > ann_texts_;  // unordered_map since pointers must not change
	Row* row_;
	uint64_t prev_ann_start_sample_;
};

}  // namespace decode
}  // namespace data
}  // namespace pv

#endif // PULSEVIEW_PV_DATA_DECODE_ROWDATA_HPP
