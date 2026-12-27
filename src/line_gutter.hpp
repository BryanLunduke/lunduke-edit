// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LUNDUKEEDIT_LINE_GUTTER_HPP
#define LUNDUKEEDIT_LINE_GUTTER_HPP

#include <gtkmm/adjustment.h>
#include <gtkmm/drawingarea.h>
#include <gtkmm/textview.h>
#include <pangomm/fontdescription.h>

#include <functional>
#include <vector>

namespace lundukeedit {

// Narrow left gutter that paints 1-based line numbers, scrolled in sync
// with an associated Gtk::TextView (no GtkSourceView required).
class LineGutter : public Gtk::DrawingArea {
public:
  explicit LineGutter(Gtk::TextView& text_view);
  ~LineGutter() override;

  void set_visible_gutter(bool visible);
  bool gutter_visible() const { return visible_; }

  void refresh();
  // Rebind to the adjustment the text view is actually scrolling with.
  void follow_view_adjustment();
  bool follows_text_view_adjustment() const;
  // Rebind to the buffer the text view is actually displaying.
  void follow_view_buffer();
  bool follows_text_view_buffer() const;
  // Optional logical line mapping for documents with virtual display breaks.
  // logical_line_for(buf_line) returns 1-based logical line number;
  // is_continuation(buf_line) returns true for 'v' continuation lines (blank);
  // logical_count() returns total logical lines for gutter width sizing.
  using LogicalLineFn = std::function<int(int)>;
  using IsContinuationFn = std::function<bool(int)>;
  using LogicalCountFn = std::function<int()>;
  void set_logical_line_callbacks(LogicalLineFn logical_line_for,
                                  IsContinuationFn is_continuation,
                                  LogicalCountFn logical_count);
  // 1-based line numbers the gutter would paint for the current scroll
  // position, including the empty line after a trailing newline.
  std::vector<int> visible_line_numbers() const;

protected:
  bool on_draw(const Cairo::RefPtr<Cairo::Context>& cr) override;
  void on_size_allocate(Gtk::Allocation& allocation) override;

private:
  void on_buffer_changed();
  void on_vadj_changed();
  void update_width();
  Pango::FontDescription editor_font() const;

  Gtk::TextView& text_view_;
  bool visible_{true};
  int digit_width_{8};
  Glib::RefPtr<Gtk::Adjustment> bound_vadj_;
  Glib::RefPtr<Gtk::TextBuffer> bound_buffer_;
  sigc::connection buffer_changed_;
  sigc::connection buffer_replaced_;
  sigc::connection vadj_value_changed_;
  sigc::connection vadj_props_changed_;
  sigc::connection vadj_replaced_;
  sigc::connection mark_set_;
  sigc::connection size_alloc_;
  LogicalLineFn logical_line_for_;
  IsContinuationFn is_continuation_;
  LogicalCountFn logical_count_;
};

}  // namespace lundukeedit

#endif
