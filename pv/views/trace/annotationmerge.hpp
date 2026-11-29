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

#ifndef PULSEVIEW_PV_VIEWS_TRACE_ANNOTATIONMERGE_HPP
#define PULSEVIEW_PV_VIEWS_TRACE_ANNOTATIONMERGE_HPP

#include <climits>
#include <cmath>
#include <vector>

#include <QtGlobal>

#include <pv/data/decode/rowdata.hpp>

namespace pv {
namespace views {
namespace trace {

/**
 * Decides how the annotations of a row are drawn: annotations that fit a
 * label are drawn on their own, the others are gathered into visual blocks
 * of annotations less than a pixel apart.
 *
 * is_separate(a, width) tells whether annotation a, width pixels wide, fits
 * a label; it is only asked for annotations at least min_label_width wide.
 * draw_one(a) draws a single annotation, draw_block(start, end, ann_class,
 * uniform_class) a block, both in pixels.
 */
template<typename IsSeparate, typename DrawOne, typename DrawBlock>
void merge_annotation_blocks(
	const std::vector<pv::data::decode::AnnotationBlock>& items,
	double samples_per_pixel, double pixels_offset, qreal min_label_width,
	IsSeparate is_separate, DrawOne draw_one, DrawBlock draw_block)
{
	using pv::data::decode::Annotation;

	uint32_t block_class = 0;
	bool block_class_uniform = true;
	qreal block_start = 0;
	size_t block_ann_count = 0;

	const Annotation* prev_ann = nullptr;
	qreal prev_end = INT_MIN;

	auto flush = [&]() {
		if (block_ann_count == 1)
			draw_one(prev_ann);
		else if (block_ann_count > 0)
			draw_block(block_start, prev_end, block_class, block_class_uniform);
		block_ann_count = 0;
	};

	for (const pv::data::decode::AnnotationBlock& item : items) {
		const qreal a_start = item.start_sample / samples_per_pixel - pixels_offset;
		const qreal first_end = item.first_end / samples_per_pixel - pixels_offset;
		const qreal a_end = item.last_end / samples_per_pixel - pixels_offset;

		// A run is never wide enough for a label (see AnnotationBlock)
		bool a_is_separate = false;
		if (item.count == 1) {
			const qreal a_width = a_end - a_start;
			if (a_width >= min_label_width)
				a_is_separate = is_separate(item.first, a_width);
		}

		// Were the previous and this annotation more than a pixel apart?
		const qreal delta = first_end - prev_end;
		if ((std::abs(delta) > 1) || a_is_separate)
			flush();

		if (a_is_separate) {
			draw_one(item.first);
			// Next annotation must start a new block. delta will be > 1
			// because we set prev_end to INT_MIN but that's okay since
			// block_ann_count will be 0 and nothing will be drawn
			prev_end = INT_MIN;
			block_ann_count = 0;
			continue;
		}

		if (block_ann_count == 0) {
			block_start = a_start;
			block_class = item.first_class;
			block_class_uniform = item.uniform_class;
		} else if (!item.uniform_class || (item.first_class != block_class))
			block_class_uniform = false;

		prev_end = a_end;
		prev_ann = item.first;
		block_ann_count += item.count;
	}

	flush();
}

}  // namespace trace
}  // namespace views
}  // namespace pv

#endif // PULSEVIEW_PV_VIEWS_TRACE_ANNOTATIONMERGE_HPP
