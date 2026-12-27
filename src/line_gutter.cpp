// SPDX-License-Identifier: GPL-3.0-or-later

#include "line_gutter.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace lundukeedit {

namespace {

struct GutterPaint {
  int number{0};
  int y{0};
  int height{0};
};

// Lines the gutter should number for this scroll position. forward_line()
// returns false when it lands on the empty line after a trailing newline,
// because that position is the end iterator, even though the line number
// did advance. Stopping on the false return skips that line.
std::vector<GutterPaint> collect_gutter_rows(
    Gtk::TextView& text_view, int widget_height,
    const LineGutter::LogicalLineFn& logical_line_for,
    const LineGutter::IsContinuationFn& is_continuation) {
  std::vector<GutterPaint> rows;
  auto buf = text_view.get_buffer();
  if (!buf) {
    return rows;
  }
  Gdk::Rectangle visible_rect;
  text_view.get_visible_rect(visible_rect);

  Gtk::TextIter start;
  text_view.get_iter_at_location(start, visible_rect.get_x(),
                                 visible_rect.get_y());
  start.set_line_offset(0);

  const int last_line = std::max(0, buf->get_line_count() - 1);
  const int min_line_px = 8;
  const int row_budget =
      std::max(visible_rect.get_height(), widget_height) / min_line_px + 4;
  int last_visible = start.get_line() + std::min(row_budget, 200);
  if (last_visible > last_line) {
    last_visible = last_line;
  }

  Gtk::TextIter iter = start;
  if (iter.get_line() > 0) {
    iter.backward_line();
  }

  const int first_buf_line = iter.get_line();
  int logical_line =
      logical_line_for ? logical_line_for(first_buf_line) : (first_buf_line + 1);
  bool first_row = true;

  while (true) {
    const int buf_line = iter.get_line();
    if (buf_line > last_visible) {
      break;
    }
    const bool continuation = is_continuation && is_continuation(buf_line);
    if (!first_row && !continuation) {
      ++logical_line;
    }
    first_row = false;

    Gdk::Rectangle loc;
    text_view.get_iter_location(iter, loc);
    int wx = 0;
    int wy = 0;
    text_view.buffer_to_window_coords(Gtk::TEXT_WINDOW_TEXT, loc.get_x(),
                                      loc.get_y(), wx, wy);
    const int y = wy;
    if (y > widget_height + loc.get_height()) {
      break;
    }
    if (y + loc.get_height() >= 0 && !continuation) {
      rows.push_back(GutterPaint{logical_line, y, loc.get_height()});
    }
    if (iter.get_line() >= last_line) {
      break;
    }
    const int prev = iter.get_line();
    iter.forward_line();
    if (iter.get_line() == prev) {
      break;
    }
  }
  return rows;
}

}  // namespace

LineGutter::LineGutter(Gtk::TextView& text_view) : text_view_(text_view) {
  set_size_request(36, -1);
  set_hexpand(false);
  set_vexpand(true);

  // The text view's adjustment is replaced when it is added to a scrolled
  // window. Follow that property so scroll redraws use the live adjustment,
  // not the one that existed before the view was packed.
  vadj_replaced_ = text_view_.property_vadjustment().signal_changed().connect(
      sigc::mem_fun(*this, &LineGutter::follow_view_adjustment));
  follow_view_adjustment();

  buffer_replaced_ = text_view_.property_buffer().signal_changed().connect(
      sigc::mem_fun(*this, &LineGutter::follow_view_buffer));
  follow_view_buffer();

  size_alloc_ = text_view_.signal_size_allocate().connect_notify(
      [this](Gtk::Allocation&) { queue_draw(); });

  update_width();
}

LineGutter::~LineGutter() {
  buffer_replaced_.disconnect();
  buffer_changed_.disconnect();
  mark_set_.disconnect();
  vadj_replaced_.disconnect();
  vadj_value_changed_.disconnect();
  vadj_props_changed_.disconnect();
  size_alloc_.disconnect();
}

void LineGutter::set_visible_gutter(bool visible) {
  visible_ = visible;
  set_visible(visible);
  if (visible) {
    update_width();
  }
}

void LineGutter::set_logical_line_callbacks(LogicalLineFn logical_line_for,
                                            IsContinuationFn is_continuation,
                                            LogicalCountFn logical_count) {
  logical_line_for_ = std::move(logical_line_for);
  is_continuation_ = std::move(is_continuation);
  logical_count_ = std::move(logical_count);
  if (logical_line_for_ || is_continuation_ || logical_count_) {
    refresh();
  }
}

void LineGutter::refresh() {
  update_width();
  queue_draw();
}

void LineGutter::on_buffer_changed() {
  update_width();
  queue_draw();
}

void LineGutter::on_vadj_changed() { queue_draw(); }

void LineGutter::follow_view_adjustment() {
  vadj_value_changed_.disconnect();
  vadj_props_changed_.disconnect();
  bound_vadj_.reset();

  auto vadj = text_view_.get_vadjustment();
  if (!vadj) {
    return;
  }
  bound_vadj_ = vadj;
  vadj_value_changed_ = vadj->signal_value_changed().connect(
      sigc::mem_fun(*this, &LineGutter::on_vadj_changed));
  vadj_props_changed_ = vadj->signal_changed().connect(
      sigc::mem_fun(*this, &LineGutter::on_vadj_changed));
  queue_draw();
}

bool LineGutter::follows_text_view_adjustment() const {
  auto vadj = text_view_.get_vadjustment();
  return vadj && bound_vadj_ && vadj == bound_vadj_;
}

void LineGutter::follow_view_buffer() {
  buffer_changed_.disconnect();
  mark_set_.disconnect();
  bound_buffer_.reset();

  auto buf = text_view_.get_buffer();
  if (!buf) {
    return;
  }
  bound_buffer_ = buf;
  buffer_changed_ = buf->signal_changed().connect(
      sigc::mem_fun(*this, &LineGutter::on_buffer_changed));
  mark_set_ = buf->signal_mark_set().connect(
      [this](const Gtk::TextBuffer::iterator&,
             const Glib::RefPtr<Gtk::TextBuffer::Mark>&) {
        queue_draw();
      });
  refresh();
}

bool LineGutter::follows_text_view_buffer() const {
  auto buf = text_view_.get_buffer();
  return buf && bound_buffer_ && buf == bound_buffer_;
}

void LineGutter::on_size_allocate(Gtk::Allocation& allocation) {
  Gtk::DrawingArea::on_size_allocate(allocation);
  queue_draw();
}

void LineGutter::update_width() {
  auto buf = text_view_.get_buffer();
  if (!buf) {
    return;
  }
  const int lines = std::max(1, logical_count_ ? logical_count_() : buf->get_line_count());
  int digits = 1;
  for (int n = lines; n >= 10; n /= 10) {
    ++digits;
  }

  auto layout = create_pango_layout("0");
  auto desc = editor_font();
  layout->set_font_description(desc);
  int tw = 0, th = 0;
  layout->get_pixel_size(tw, th);
  digit_width_ = std::max(6, tw);

  const int pad = 10;
  const int width = digits * digit_width_ + pad;
  set_size_request(width, -1);
}

std::vector<int> LineGutter::visible_line_numbers() const {
  std::vector<int> numbers;
  const auto rows = collect_gutter_rows(text_view_, get_allocated_height(),
                                        logical_line_for_, is_continuation_);
  numbers.reserve(rows.size());
  for (const auto& row : rows) {
    numbers.push_back(row.number);
  }
  return numbers;
}

bool LineGutter::on_draw(const Cairo::RefPtr<Cairo::Context>& cr) {
  const int width = get_allocated_width();
  const int height = get_allocated_height();

  // Classic light-gray gutter.
  cr->set_source_rgb(0.90, 0.90, 0.90);
  cr->rectangle(0, 0, width, height);
  cr->fill();

  // Right edge separator.
  cr->set_source_rgb(0.70, 0.70, 0.70);
  cr->set_line_width(1.0);
  cr->move_to(width - 0.5, 0);
  cr->line_to(width - 0.5, height);
  cr->stroke();

  auto font_desc = editor_font();
  cr->set_source_rgb(0.35, 0.35, 0.40);

  for (const auto& row : collect_gutter_rows(text_view_, height,
                                             logical_line_for_, is_continuation_)) {
    auto layout = create_pango_layout(std::to_string(row.number));
    layout->set_font_description(font_desc);
    int tw = 0;
    int th = 0;
    layout->get_pixel_size(tw, th);
    const int x = width - tw - 6;
    const int text_y = row.y + std::max(0, (row.height - th) / 2);
    cr->move_to(x, text_y);
    layout->show_in_cairo_context(cr);
  }
  return true;
}

Pango::FontDescription LineGutter::editor_font() const {
  // The editing face is a tag on the buffer. The style context stays on
  // the theme size after the view has been realized, so line numbers would
  // otherwise keep the startup font.
  auto buf = text_view_.get_buffer();
  if (buf) {
    if (auto tag = buf->get_tag_table()->lookup("lunduke-editor-font")) {
      const auto desc = tag->property_font_desc().get_value();
      if (!desc.get_family().empty() && desc.get_size() > 0) {
        return desc;
      }
    }
  }
  auto ctx = text_view_.get_style_context();
  return ctx->get_font(ctx->get_state());
}

}  // namespace lundukeedit
