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

private:
	/// Number of annotations covered by one entry of block_max_end_
	static const size_t IndexBlockSize;

	deque<Annotation> annotations_;

	// block_max_end_[b] is the largest end sample of the annotations
	// [0, (b + 1) * IndexBlockSize). It never decreases, so a binary search
	// finds the first block that can contain an annotation ending after a
	// given sample, while annotations_ itself is sorted by start sample.
	vector<uint64_t> block_max_end_;
	unordered_map<QString, vector<QString> > ann_texts_;  // unordered_map since pointers must not change
	Row* row_;
	uint64_t prev_ann_start_sample_;
};

}  // namespace decode
}  // namespace data
}  // namespace pv

#endif // PULSEVIEW_PV_DATA_DECODE_ROWDATA_HPP
