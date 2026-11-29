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

#include <algorithm>
#include <cassert>

#include <pv/data/decode/decoder.hpp>
#include <pv/data/decode/row.hpp>
#include <pv/data/decode/rowdata.hpp>

using std::max;
using std::upper_bound;
using std::vector;

namespace pv {
namespace data {
namespace decode {

const size_t RowData::IndexBlockSize = 64;

// Levels are only kept if they have at most 1/SpanMinReduction as many runs
// as annotations, checked once SpanCheckCount annotations are covered
static const size_t SpanMinReduction = 4;
static const size_t SpanCheckCount = 4096;
static const unsigned int SpanMaxLevel = 31;

RowData::RowData(Row* row) :
	row_(row),
	prev_ann_start_sample_(0)
{
	assert(row);
}

const Row* RowData::row() const
{
	return row_;
}

uint64_t RowData::get_max_sample() const
{
	if (annotations_.empty())
		return 0;
	return annotations_.back().end_sample();
}

uint64_t RowData::get_annotation_count() const
{
	return annotations_.size();
}

void RowData::get_annotation_subset(
	deque<const pv::data::decode::Annotation*> &dest,
	uint64_t start_sample, uint64_t end_sample) const
{
	// Determine whether we must apply per-class filtering or not
	bool all_ann_classes_enabled = true;
	bool all_ann_classes_disabled = true;

	uint32_t max_ann_class_id = 0;
	for (AnnotationClass* c : row_->ann_classes()) {
		if (!c->visible())
			all_ann_classes_enabled = false;
		else
			all_ann_classes_disabled = false;
		if (c->id > max_ann_class_id)
			max_ann_class_id = c->id;
	}

	if (all_ann_classes_disabled && !all_ann_classes_enabled)
		return;

	// Annotations before the first block whose max end sample exceeds
	// start_sample all end at or before start_sample
	const size_t first_block = upper_bound(block_max_end_.begin(),
		block_max_end_.end(), start_sample) - block_max_end_.begin();
	auto it = annotations_.begin() +
		std::min(first_block * IndexBlockSize, annotations_.size());

	// Annotations from the first one starting after end_sample are past
	// the range
	const auto last = upper_bound(it, annotations_.end(), end_sample,
		[](uint64_t sample, const Annotation& a) {
			return sample < a.start_sample(); });

	if (all_ann_classes_enabled) {
		// No filtering, send everyting out as-is
		for (; it != last; it++)
			if (it->end_sample() > start_sample)
				dest.push_back(&(*it));
	} else {
		// Filter out invisible annotation classes
		vector<size_t> class_visible;
		class_visible.resize(max_ann_class_id + 1, 0);
		for (AnnotationClass* c : row_->ann_classes())
			if (c->visible())
				class_visible[c->id] = 1;

		for (; it != last; it++)
			if ((class_visible[it->ann_class_id()]) &&
				(it->end_sample() > start_sample))
				dest.push_back(&(*it));
	}
}

bool RowData::all_classes_visible() const
{
	for (AnnotationClass* c : row_->ann_classes())
		if (!c->visible())
			return false;
	return true;
}

void RowData::get_annotation_blocks(vector<AnnotationBlock> &dest,
	uint64_t start_sample, uint64_t end_sample, double samples_per_pixel) const
{
	SpanLevel* level = all_classes_visible() ?
		span_level(samples_per_pixel) : nullptr;

	if (!level) {
		deque<const Annotation*> anns;
		get_annotation_subset(anns, start_sample, end_sample);
		for (const Annotation* a : anns)
			dest.push_back({a, a->start_sample(), a->end_sample(), a->end_sample(),
				1, a->ann_class_id(), true});
		return;
	}

	const vector<Span>& spans = level->spans;

	// The first annotation that can overlap the range, as in
	// get_annotation_subset(), and the run that contains it
	const size_t first_block = upper_bound(block_max_end_.begin(),
		block_max_end_.end(), start_sample) - block_max_end_.begin();
	const size_t first_ann = first_block * IndexBlockSize;

	auto it = upper_bound(spans.begin(), spans.end(), first_ann,
		[](size_t idx, const Span& s) { return idx < s.first; });
	if (it != spans.begin())
		it--;

	const auto last = upper_bound(it, spans.end(), end_sample,
		[](uint64_t sample, const Span& s) { return sample < s.start_sample; });

	for (; it != last; it++)
		if (it->max_end > start_sample)
			dest.push_back({&annotations_[it->first], it->start_sample,
				it->first_end, it->last_end, it->count, it->first_class,
				it->uniform_class});
}

RowData::SpanLevel* RowData::span_level(double samples_per_pixel) const
{
	// The coarsest level whose gap is at most a pixel
	unsigned int k = 0;
	double gap = 4;
	while ((gap <= samples_per_pixel) && (k < SpanMaxLevel)) {
		k++;
		gap *= 4;
	}
	if (k == 0)
		return nullptr;

	if (span_levels_.size() < k)
		span_levels_.resize(k);

	SpanLevel &level = span_levels_[k - 1];
	if (level.gap == 0)
		level.gap = (uint64_t)1 << (2 * k);

	if (level.useless)
		return nullptr;

	extend_span_level(level);

	return level.useless ? nullptr : &level;
}

void RowData::extend_span_level(SpanLevel &level) const
{
	const uint64_t gap = level.gap;

	for (size_t i = level.built; i < annotations_.size(); i++) {
		const Annotation &a = annotations_[i];
		const bool is_short = (a.end_sample() - a.start_sample()) < gap;

		Span* s = level.spans.empty() ? nullptr : &level.spans.back();
		const bool join = s && s->joinable && is_short &&
			(((a.end_sample() > s->last_end) ? a.end_sample() - s->last_end :
				s->last_end - a.end_sample()) < gap);

		if (join) {
			s->last_end = a.end_sample();
			s->max_end = max(s->max_end, a.end_sample());
			s->count++;
			if (a.ann_class_id() != s->first_class)
				s->uniform_class = false;
		} else
			level.spans.push_back({a.start_sample(), a.end_sample(),
				a.end_sample(), a.end_sample(), i, 1, a.ann_class_id(),
				true, is_short});
	}
	level.built = annotations_.size();

	if ((level.built >= SpanCheckCount) &&
		(level.spans.size() * SpanMinReduction > level.built)) {
		level.useless = true;
		vector<Span>().swap(level.spans);
	}
}

void RowData::truncate_span_levels(size_t pos)
{
	for (SpanLevel &level : span_levels_) {
		if (level.useless || (level.built <= pos))
			continue;

		// Drop the run containing pos and all after it
		auto it = upper_bound(level.spans.begin(), level.spans.end(), pos,
			[](size_t idx, const Span& s) { return idx < s.first; });
		if (it != level.spans.begin())
			it--;
		level.spans.erase(it, level.spans.end());
		level.built = level.spans.empty() ? 0 :
			level.spans.back().first + level.spans.back().count;
	}
}

const deque<Annotation>& RowData::annotations() const
{
	return annotations_;
}

const Annotation* RowData::emplace_annotation(srd_proto_data *pdata)
{
	const srd_proto_data_annotation *const pda = (const srd_proto_data_annotation*)pdata->data;

	return emplace_annotation(pdata->start_sample, pdata->end_sample,
		intern_texts(pda->ann_text), pda->ann_class);
}

const vector<QString>* RowData::intern_texts(const char* const* ann_texts)
{
	// Look up the longest annotation text to see if we have it in storage.
	// This implies that if the longest text is the same, the shorter texts
	// are expected to be the same, too. PDs that violate this assumption
	// should be considered broken.
	const QString ann0 = QString::fromUtf8(ann_texts[0]);
	vector<QString>* storage_entry = &(ann_texts_[ann0]);

	if (storage_entry->empty()) {
		while (*ann_texts) {
			storage_entry->emplace_back(QString::fromUtf8(*ann_texts));
			ann_texts++;
		}
		storage_entry->shrink_to_fit();
	}

	return storage_entry;
}

const Annotation* RowData::emplace_annotation(uint64_t start_sample,
	uint64_t end_sample, const vector<QString>* texts, uint32_t ann_class_id)
{
	const Annotation* result = nullptr;

	// We insert the annotation in a way so that the annotation list
	// is sorted by start sample. Otherwise, we'd have to sort when
	// painting, which is expensive

	if (start_sample < prev_ann_start_sample_) {
		// Find location to insert the annotation at

		auto it = annotations_.end();
		do {
			it--;
		} while ((it->start_sample() > start_sample) && (it != annotations_.begin()));

		// Allow inserting at the front
		if (it != annotations_.begin())
			it++;

		it = annotations_.emplace(it, start_sample, end_sample,
			texts, ann_class_id, this);
		result = &(*it);
		update_index(it - annotations_.begin());
		truncate_span_levels(it - annotations_.begin());
	} else {
		annotations_.emplace_back(start_sample, end_sample,
			texts, ann_class_id, this);
		result = &(annotations_.back());
		prev_ann_start_sample_ = start_sample;
		update_index(annotations_.size() - 1);
	}

	return result;
}

void RowData::update_index(size_t pos)
{
	size_t block = pos / IndexBlockSize;

	if (pos + 1 == annotations_.size()) {
		// Appended: only the last block changes
		const uint64_t prev = block_max_end_.empty() ? 0 : block_max_end_.back();
		if (block == block_max_end_.size())
			block_max_end_.push_back(prev);
		block_max_end_.back() = max(block_max_end_.back(),
			annotations_.back().end_sample());
		return;
	}

	block_max_end_.resize((annotations_.size() + IndexBlockSize - 1) / IndexBlockSize);

	uint64_t max_end = (block > 0) ? block_max_end_[block - 1] : 0;
	auto it = annotations_.begin() + block * IndexBlockSize;

	// An append only changes the last block; an insert shifts all
	// annotations after it, so the blocks from there on are recomputed
	for (; block < block_max_end_.size(); block++) {
		const auto block_end = annotations_.begin() +
			std::min((block + 1) * IndexBlockSize, annotations_.size());
		for (; it != block_end; it++)
			max_end = max(max_end, it->end_sample());
		block_max_end_[block] = max_end;
	}
}

}  // namespace decode
}  // namespace data
}  // namespace pv
