// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef LUNDUKEEDIT_MAIN_WINDOW_HPP
#define LUNDUKEEDIT_MAIN_WINDOW_HPP

#include "find_replace_dialog.hpp"
#include "line_gutter.hpp"

#include <giomm/asyncresult.h>
#include <gdkmm/cursor.h>
#include <gdkmm/dragcontext.h>
#include <gtkmm/applicationwindow.h>
#include <gtkmm/box.h>
#include <gtkmm/clipboard.h>
#include <gtkmm/selectiondata.h>
#include <gtkmm/checkmenuitem.h>
#include <gtkmm/frame.h>
#include <gtkmm/infobar.h>
#include <gtkmm/label.h>
#include <gtkmm/menu.h>
#include <gtkmm/menubar.h>
#include <gtkmm/menuitem.h>
#include <gtkmm/radiomenuitem.h>
#include <gtkmm/cssprovider.h>
#include <gtkmm/scrolledwindow.h>
#include <gtkmm/texttag.h>
#include <gtkmm/separatormenuitem.h>
#include <gtkmm/statusbar.h>
#include <gtkmm/pagesetup.h>
#include <gtkmm/printoperation.h>
#include <gtkmm/printsettings.h>
#include <sigc++/connection.h>

#include <gtksourceviewmm.h>
#include <pangomm/layout.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

typedef struct _GtkTextView GtkTextView;

namespace lundukeedit {

class Application;
struct EditChecks;

class MainWindow : public Gtk::ApplicationWindow {
public:
  explicit MainWindow(Application& app);
  ~MainWindow() override;

  void load_seed_sample();
  // discard_already_confirmed is true after File → Open / Open Recent
  // already asked about unsaved changes. A second open of this window's
  // path re-reads the file when it changed on disk.
  bool open_file(const std::string& path, bool discard_already_confirmed = false);
  bool open_file_body(const std::string& path);
  // Launch (command line / file manager) open. A path that does not exist
  // yet becomes an empty document bound to that path, so the first Save
  // creates it. Every other open failure behaves like open_file.
  bool open_file_or_new(const std::string& path);
  // Continue is close, quit, and File → New / Open. ReloadDisk is the
  // question after the user already chose Reload on a file that changed.
  enum class DiscardKind { Continue, ReloadDisk };
  // Asks before dropping unsaved edits. False means the caller must keep
  // the current buffer (Cancel, or Save that did not succeed).
  bool confirm_discard_or_save(DiscardKind kind = DiscardKind::Continue);
  bool is_loading() const { return loading_; }
  void cancel_load_for_quit();

  // True when this window is a clean untitled document with no text.
  // A second-instance open may reuse it only while it is also focused.
  bool is_empty_untitled() const;

  // True when this window is showing the same file as path (symlinks
  // included). A second open presents that window instead of loading again.
  bool edits_path(const std::string& path) const;

  void rebuild_recents_menu();

#ifdef LUNDUKE_EDIT_TEST_HOOKS
  // Test seams. Null unless a behavior test installs them. The production
  // binary is built without LUNDUKE_EDIT_TEST_HOOKS, so these are absent.
  static ssize_t (*test_write_hook_)(int fd, const void* buf, std::size_t n,
                                     bool inplace_copy);
  static int (*test_dir_fsync_hook_)(int fd);
  static std::function<void(MainWindow*)> test_during_large_confirm_;
  static std::function<const char*(MainWindow*)> test_discard_choice_;
#endif

  // Affirmative response on the stat-failure question. Enter runs Save As.
  static constexpr int kPromptSaveAs = 100;

  enum class NewlineStyle { Lf, Crlf, Cr };

protected:
  bool on_delete_event(GdkEventAny* event) override;
  bool on_key_press_event(GdkEventKey* event) override;
  bool on_key_release_event(GdkEventKey* event) override;
  bool on_focus_in_event(GdkEventFocus* event) override;

private:
  friend struct EditChecks;
  void build_ui();
  void build_menus();
  void update_title();
  void update_status();
  void update_cursor_status();
  void update_bytes_status();
  std::size_t cached_save_bytes() const;
  void update_undo_redo_sensitivity();
  void set_dirty(bool dirty);
  void refresh_dirty_from_buffer();
  void on_modified_changed();
  bool save_document();
  bool save_as_dialog();
  bool save_to_path(const std::string& path);
  void report_error(const Glib::ustring& primary,
                    const Glib::ustring& secondary);
  static std::string ensure_save_as_path(std::string path);
  static bool parse_go_to_line(const std::string& text, int& line);
  int display_column_at(const Gtk::TextIter& iter) const;
  bool is_virtual_continuation(int buf_line) const;
  int logical_line_for_buffer_line(int buf_line) const;
  int logical_line_count() const;
  int buffer_line_for_logical_line(int logical_line) const;
  int logical_display_column_at(const Gtk::TextIter& iter) const;
  bool on_text_view_key_press(GdkEventKey* event);
  bool handle_internal_buffer_drop(MainWindow* src_win, int x, int y,
                                   bool is_move);
  Glib::ustring current_basename() const;
  Glib::RefPtr<Gsv::Buffer> buffer();

  void on_text_inserted(const Gtk::TextBuffer::iterator& pos,
                        const Glib::ustring& text, int bytes);
  void on_text_erased(const Gtk::TextBuffer::iterator& start,
                      const Gtk::TextBuffer::iterator& end);
  void note_loaded_text(const Glib::ustring& text);
  void force_wrap_off();
  bool confirm_large_open(const std::string& path);
  bool clipboard_paste_allowed();
  void handle_copy_clipboard(GtkTextView* view);
  void handle_cut_clipboard(GtkTextView* view);
  void handle_paste_clipboard(GtkTextView* view);
  void handle_drag_data_get(GtkWidget* widget, GdkDragContext* context,
                            GtkSelectionData* selection_data, guint info,
                            guint time);
  void sync_primary_selection();
  void release_primary_clipboard();
  void restore_primary_clipboard_for_view();
  static std::vector<Glib::ustring> parse_uri_list_fallback(const char* raw,
                                                            int len);
  std::string extract_logical_range(const Glib::RefPtr<Gsv::Buffer>& buf,
                                    const Gtk::TextIter& start,
                                    const Gtk::TextIter& end) const;
  bool has_virtual_breaks(const Glib::RefPtr<Gsv::Buffer>& buf) const;
  std::size_t count_virtual_breaks_in_source_lines() const;
  bool search_with_virtual_breaks(const Glib::RefPtr<Gsv::Buffer>& buf,
                                  const Gtk::TextIter& from,
                                  const Gtk::TextIter& limit,
                                  const Glib::ustring& needle,
                                  bool case_sensitive, bool backward,
                                  Gtk::TextIter& match_start,
                                  Gtk::TextIter& match_end) const;
  std::vector<char> compute_replaced_kinds(
      const Glib::RefPtr<Gsv::Buffer>& buf,
      const std::vector<std::pair<int, int>>& hits,
      const Glib::ustring& repl) const;
  bool read_clipboard_text(const Glib::RefPtr<Gtk::Clipboard>& clip,
                           Glib::ustring& out);
  void insert_pasted_text(const Glib::ustring& text);
  void insert_primary_paste(const Glib::ustring& text, GdkEventButton* event);
  bool on_text_button_press(GdkEventButton* event);
  bool on_text_button_release(GdkEventButton* event);
  void on_drag_data_received(const Glib::RefPtr<Gdk::DragContext>& context,
                             int x, int y, const Gtk::SelectionData& data,
                             guint info, guint time);
  void on_window_drag_data_received(const Glib::RefPtr<Gdk::DragContext>& context,
                                    int x, int y, const Gtk::SelectionData& data,
                                    guint info, guint time);
  void open_dropped_uris(const std::vector<Glib::ustring>& uris);
  void sync_overwrite_status();
  void clear_document_search_pins();
  void sync_encoding_radios();
  void maybe_restore_wrap();
  bool buffer_has_long_line();
  void note_line_length(int chars_in_line);
  void sync_long_line_window();
  bool apply_bulk_replace(int start_off, int end_off, const Glib::ustring& neu,
                          const std::vector<char>* explicit_kinds = nullptr);
  template <typename Dialog>
  int run_window_modal(Dialog& dlg);
  enum class DiskChangeChoice { Cancel, Replace, Reload };
  DiskChangeChoice confirm_file_changed(const std::string& path);
  // Same path opened again. Re-reads when the inode or mtime changed.
  // A dirty buffer is replaced only after the unsaved-changes prompt,
  // unless the caller already confirmed that prompt.
  bool reopen_same_path(const std::string& path, bool discard_already_confirmed);
  void remember_file_identity(const std::string& path);
  void track_inserted_endings(const Gtk::TextIter& pos, const Glib::ustring& text);
  void track_erased_endings(const Gtk::TextIter& start, const Gtk::TextIter& end);
  void snapshot_endings();
  void settle_ending_snapshot();
  void settle_outside_ending_snapshot();
  void apply_ending_kinds(const std::vector<char>& kinds);
  std::vector<char> ending_kinds() const;
  void clear_ending_history();
  void restore_buffer_after_failed_load(const Glib::ustring& previous_text,
                                        bool previous_modified,
                                        const std::string& previous_encoding,
                                        NewlineStyle previous_newlines);
  void remember_source_lines(const Glib::ustring& text,
                             const std::vector<char>& kinds);
  void on_find_dialog_hidden();
  void on_open_pref_utf8();
  void on_open_pref_latin1();

  // File
  void on_new();
  void clear_to_new_document();
  void bind_new_file(const std::string& path);
  void on_open();
  void on_open_recent(const std::string& path);
  void on_save();
  void on_save_as();
  void on_page_setup();
  void on_print();
  void on_close();
  void on_exit();

  void on_begin_print(const Glib::RefPtr<Gtk::PrintContext>& context);
  void on_draw_page(const Glib::RefPtr<Gtk::PrintContext>& context, int page_nr);
  int next_print_end(int offset);
  double measure_print_chunk(const Glib::RefPtr<Gtk::PrintContext>& context,
                             int width_pango, int start, int end,
                             double min_height);
  int measure_print_tab(const Glib::RefPtr<Gtk::PrintContext>& context) const;
  void configure_print_layout(const Glib::RefPtr<Pango::Layout>& layout,
                              const Glib::RefPtr<Gtk::PrintContext>& context,
                              int width_pango);
  void draw_print_layout(const Cairo::RefPtr<Cairo::Context>& cr,
                         const Glib::RefPtr<Pango::Layout>& layout, double& y,
                         int row_begin, int row_end) const;
  void remember_recent(const std::string& path);

  // Edit
  void on_undo();
  void on_redo();
  // Gtk undo on the current buffer, or one Replace All buffer swap.
  bool can_edit_undo();
  bool can_edit_redo();
  void on_cut();
  void on_copy();
  void on_paste();
  void on_select_all();

  // Search
  void on_find();
  void on_find_next();
  void on_go_to_line();

  // Text / Font / View / Encoding
  void on_toggle_wrap();
  void on_tab_width();
  void on_font();
  void on_toggle_line_numbers();
  void on_encoding_utf8();
  void on_encoding_latin1();
  void set_encoding(const std::string& encoding);
  void on_save_encoding_item(Gtk::RadioMenuItem* item,
                             const std::string& encoding);
  // Re-reads the file on disk and decodes it as |encoding| (round 9 E-1).
  bool reopen_with_encoding(const std::string& encoding);
  // Info bar above the text (invalid UTF-8, long-line display, hints).
  enum class InfoKind { Hidden, InvalidUtf8, Replaced, LongLines, SaveHint };
  void show_info(InfoKind kind, const Glib::ustring& text);
  void hide_info();
  void on_info_response(int response);
  void reset_document_extras();
  void set_open_preference(bool utf8);
  void on_about();

  void on_buffer_changed();
  void on_cursor_moved(const Gtk::TextBuffer::iterator& loc,
                       const Glib::RefPtr<Gtk::TextBuffer::Mark>& mark);
  void apply_tab_width(int spaces);
  // user_chosen is Text → Font (and a face reloaded from disk). The
  // default face keeps the monospace style class.
  void apply_font(const Pango::FontDescription& desc, bool user_chosen = false);
  void install_editor_font(const Pango::FontDescription& desc);
  void apply_editor_font_tag();
  void on_font_tag_inserted(const Gtk::TextBuffer::iterator& pos,
                           const Glib::ustring& text, int bytes);
  void refresh_disk_flags();

  // Aborted: the search for the next match stopped early (see
  // FindMatchResult). Callers must not report "Text not found." for it.
  enum class ReplaceResult { Replaced, Found, NotFound, Blocked, Aborted };
  // Aborted: the search stopped early because the window was closed or
  // hidden, the buffer was replaced or edited, or a newer search started.
  // That is not the same as NotFound, so callers must not report a miss.
  enum class FindMatchResult { Found, NotFound, Aborted };
  enum class SearchStep { Miss, Hit, Yield };

  FindMatchResult find_match(const FindOptions& opts, bool from_next);
  int count_matches(const FindOptions& opts);
  ReplaceResult replace_current(const FindOptions& opts);
  int replace_all(const FindOptions& opts);
  void clear_find_highlights();
  void highlight_all_matches(const FindOptions& opts);
  void set_find_count(int n, bool capped);
  void start_find_all(const FindOptions& opts, FindReplaceDialog* dlg);
  void start_replace_all(const FindOptions& opts, FindReplaceDialog* dlg);
  bool on_find_idle();
  bool pump_find_highlight();
  bool pump_replace();
  bool extract_replace_text(gint64 slice_start_us);
  bool build_literal_replacement(gint64 slice_start_us);
  bool build_hit_replacement(gint64 slice_start_us);
  // Large commits erase and insert in idle slices inside one user action.
  // Returns true when the idle should run again.
  bool pump_replace_commit();
  void set_replace_progress(int pct);
  bool literal_replace_possible(const FindOptions& opts,
                                const std::string& hay) const;
  // Store real heights for every line a paint can ask about.
  // Unmeasured lines report a height of 0, and GtkSourceView then walks
  // to the end of the buffer. The pixel cache also draws about half a
  // screen past the allocation, so the budget follows the window size.
  void prevalidate_viewport();
  bool on_text_view_draw(const Cairo::RefPtr<Cairo::Context>& cr);
  void reveal_loaded_view();
  void note_load_progress(int pct);
  void note_caret_for_reveal();
  bool reveal_caret_idle();
  bool caret_line_visible();
  void on_scroll_value_changed();
  bool layout_gap_before(int line, int& last_good_line);
  SearchStep step_search(bool backward, int& cursor_off, int& match_start,
                         int& match_end);
  void finish_find_scan(bool show_result);
  void cancel_find_scan();
  void end_find_user_action();
  bool confirm_huge_undo(std::size_t bytes);
  bool is_entire_word(const Gtk::TextIter& start,
                      const Gtk::TextIter& end) const;
  Gtk::TextSearchFlags search_flags(const FindOptions& opts) const;
  // False when Search Selection Only is set and there is no selection.
  // Does not widen an empty selection to the whole buffer.
  bool get_search_bounds(const FindOptions& opts, Gtk::TextIter& begin,
                         Gtk::TextIter& end);
  void ensure_find_marks();
  void pin_selection_only_range();
  void clear_selection_only_range();
  void clear_extend_anchor();
  bool selection_matches_needle(const FindOptions& opts,
                                const Gtk::TextIter& a,
                                const Gtk::TextIter& b) const;

  struct FindScan {
    enum class Kind { None, FindAll, ReplaceAll };
    Kind kind{Kind::None};
    bool active{false};
    bool cancel{false};
    bool finishing{false};
    bool started{false};
    bool counting{false};
    bool capped{false};
    bool user_action_open{false};
    FindOptions opts{};
    int cursor_off{0};
    int select_start{-1};
    int select_end{-1};
    int count{0};
    std::size_t undo_bytes{0};
    int slice_steps{0};
    FindReplaceDialog* dlg{nullptr};
    // Replace All builds the new text off to the side, in idle slices,
    // and commits it as one buffer edit. Cancel before that commit leaves
    // the buffer unchanged.
    bool collected{false};
    bool mode_chosen{false};
    bool literal{false};
    bool extract_started{false};
    bool extracted{false};
    // Distinct from the string `built`. The flag is set only after the
    // replacement text is complete and ready to commit.
    bool build_done{false};
    std::vector<std::pair<int, int>> hits;
    int replace_start{0};
    int replace_end{0};
    int extract_off{0};
    std::string hay;
    std::string folded_hay;
    std::string needle;
    std::string folded_needle;
    std::string replacement;
    std::string built;
    std::size_t scan_at{0};
    std::size_t hit_i{0};
    std::size_t byte_at{0};
    int char_at{0};
    int progress_pct{-1};
    gint64 max_slice_us{0};
    // Commit of a large built replacement. The view stays parked and one
    // user action stays open across idle yields so Cancel is a single undo.
    bool commit_started{false};
    bool commit_erased{false};
    bool commit_inserted{false};
    bool commit_parked{false};
    bool commit_applied{false};
    bool commit_keep{false};
    // The undo warning was already shown from the worst-case size, so
    // the counting pass must not ask again.
    bool huge_confirmed{false};
    int commit_off{0};
    std::size_t commit_byte{0};
    std::vector<char> commit_kinds;
    bool commit_lines_noted{false};
    std::size_t commit_line_at{0};
    // The replacement is inserted into a detached buffer. The document
    // buffer is swapped once, after that text is complete.
    bool commit_swapped{false};
    bool commit_hook_paused{false};
    int commit_prefix_off{0};
    int commit_suffix_off{0};
    std::size_t commit_prefix_bytes{0};
    std::size_t commit_suffix_bytes{0};
    std::size_t commit_prefix_nl{0};
    std::size_t commit_suffix_nl{0};
    std::size_t commit_prefix_non_bmp{0};
    std::size_t commit_suffix_non_bmp{0};
    std::size_t commit_run{0};
    bool commit_saw_long{false};
  };

  struct LoadState;
  void begin_load_chrome(const std::string& path);
  void end_load_chrome();
  // Take the document buffer off the view while a large insert runs, so
  // GtkTextView does not shape every line before the window can paint.
  void park_document_view();
  void unpark_document_view();
  void connect_document_signals();
  void disconnect_document_signals();
  void release_document_marks();
  // Point the window at a different document buffer. Signals, tags, and
  // search marks move with it. The view is updated only when it is showing
  // the document; a parked view keeps the scratch buffer.
  void adopt_document_buffer(const Glib::RefPtr<Gsv::Buffer>& neu);
  void suspend_source_features();
  void restore_source_features();
  void discard_commit_swap();
  bool insert_commit_piece(const Glib::ustring& piece);
  void update_load_status();
  bool start_async_load(const std::string& path);
  void pump_async_load();
  void fail_async_load(const std::shared_ptr<LoadState>& state,
                       const std::string& primary, const std::string& secondary);
  void abort_async_load(const std::shared_ptr<LoadState>& state);
  void finish_async_load(const std::shared_ptr<LoadState>& state);
  void schedule_load_read(const std::shared_ptr<LoadState>& state);
  void begin_load_stream(const std::shared_ptr<LoadState>& state);
  void on_load_opened(const std::shared_ptr<LoadState>& state,
                      const Glib::RefPtr<Gio::AsyncResult>& result);
  void on_load_chunk(const std::shared_ptr<LoadState>& state,
                     const Glib::RefPtr<Gio::AsyncResult>& result);
  bool on_load_idle(const std::shared_ptr<LoadState>& state);
  // Each returns true when this idle should run again.
  bool slice_load_decode(const std::shared_ptr<LoadState>& state, gint64 t0);
  bool slice_load_insert(const std::shared_ptr<LoadState>& state, gint64 t0);
  bool slice_load_tag(const std::shared_ptr<LoadState>& state, gint64 t0);
  bool slice_load_lines(const std::shared_ptr<LoadState>& state, gint64 t0);
  bool slice_load_drain(const std::shared_ptr<LoadState>& state, gint64 t0);
  bool commit_loaded_text(const std::shared_ptr<LoadState>& state);

  Application& app_;

  Gtk::Box root_{Gtk::ORIENTATION_VERTICAL};
  Gtk::MenuBar menubar_;
  Gtk::InfoBar info_bar_;
  Gtk::Label info_label_;
  InfoKind info_kind_{InfoKind::Hidden};
  // Status-bar find/progress text when the last error was reported.
  Glib::ustring status_at_last_error_;
  Gtk::Box editor_row_{Gtk::ORIENTATION_HORIZONTAL};
  Gtk::ScrolledWindow scrolled_;
  Gsv::View text_view_;
  // The document. The view shows this except while a load parks it.
  Glib::RefPtr<Gsv::Buffer> doc_buffer_;
  Glib::RefPtr<Gsv::Buffer> scratch_buffer_;
  // Detached buffer that receives a Replace All commit. Not shown.
  Glib::RefPtr<Gsv::Buffer> commit_swap_buffer_;
  Glib::RefPtr<Gtk::TextTag> commit_swap_font_;
  bool commit_swap_undo_open_{false};
  std::vector<sigc::connection> doc_conns_;
  bool view_parked_{false};
  // The next expose of a just-attached large buffer must measure the
  // visible lines before GtkSourceView walks them.
  bool layout_guard_{false};
  // gtk_text_layout_validate emits changed, which can re-enter draw.
  bool validating_layout_{false};
  // How far gtk_text_layout_validate has been asked to measure since the
  // first line last had no stored height. Not the layout's own height:
  // get_line_at_y clamps to that and reports a measured line for a y that
  // is still unmeasured.
  int validated_through_px_{0};
  // Replace All's commit rewrites the document off-screen. Status and the
  // byte count stay put until the swap finishes.
  bool bytes_frozen_{false};
  // One Replace All is one entry beside GtkSourceUndoManager, not a
  // change inside it. The entry swaps document buffers. Edits made on a
  // buffer stay in that buffer's own undo manager, so typing after a
  // replace is undone before the swap, and redo walks back the same way.
  struct DocGeneration {
    Glib::RefPtr<Gsv::Buffer> buffer;
    std::size_t utf8_bytes{0};
    std::size_t newline_count{0};
    std::size_t non_bmp_chars{0};
    bool had_lines{false};
    bool long_line{false};
    std::size_t virtual_breaks{0};
    std::vector<char> kinds;
    std::vector<std::vector<char>> ending_undo;
    std::vector<std::vector<char>> ending_redo;
  };
  std::vector<DocGeneration> hist_undo_;
  std::vector<DocGeneration> hist_redo_;
  DocGeneration staged_replace_;
  bool staged_replace_ready_{false};
  // Set while undo, redo, or a swap runs, so a nested user-action does
  // not clear the redo stack those calls are walking.
  bool history_replay_{false};
  // Buffer that was current the last time the document matched disk.
  // Gtk's modified flag is authoritative only on this object.
  Glib::RefPtr<Gsv::Buffer> save_buffer_;
  void stage_replace_undo();
  void remember_replace_undo(const Glib::RefPtr<Gsv::Buffer>& previous);
  void discard_staged_replace();
  // Cancel before the swap. Put line notes and the ending stacks back
  // to the snapshot taken when the commit started.
  void abandon_staged_replace();
  void drop_redo_generations();
  void drop_swap_history();
  DocGeneration capture_generation();
  void install_generation(DocGeneration& frame);
  void swap_generations(std::vector<DocGeneration>& from,
                        std::vector<DocGeneration>& onto);
  void finish_history_step();
  bool source_features_suspended_{false};
  bool saved_highlight_syntax_{true};
  bool saved_highlight_brackets_{true};
  sigc::connection source_feature_idle_;
  bool follow_caret_{false};
  bool adjusting_scroll_{false};
  int follow_caret_spins_{0};
  int follow_line_{0};
  double follow_caret_upper_{-1};
  sigc::connection caret_reveal_idle_;
  LineGutter* gutter_{nullptr};

  Gtk::Box status_box_{Gtk::ORIENTATION_HORIZONTAL, 0};
  Gtk::Frame status_pos_frame_;
  Gtk::Frame status_mode_frame_;
  Gtk::Frame status_enc_frame_;
  Gtk::Frame status_find_frame_;
  Gtk::Frame status_bytes_frame_;
  Gtk::Label status_pos_{"Ln 1, Col 1"};
  Gtk::Label status_mode_{"Insert"};
  Gtk::Label status_enc_{"UTF-8"};
  Gtk::Label status_find_;
  Gtk::Label status_bytes_{"0 bytes"};

  Gtk::CheckMenuItem* wrap_item_{nullptr};
  Gtk::CheckMenuItem* line_numbers_item_{nullptr};
  Gtk::MenuItem* undo_item_{nullptr};
  Gtk::MenuItem* redo_item_{nullptr};
  Gtk::Menu* recents_menu_{nullptr};
  Gtk::RadioMenuItem* enc_utf8_item_{nullptr};
  Gtk::RadioMenuItem* enc_latin1_item_{nullptr};
  Gtk::RadioMenuItem* enc_utf16le_item_{nullptr};
  Gtk::RadioMenuItem* enc_utf16be_item_{nullptr};
  Gtk::MenuItem* reopen_enc_item_{nullptr};
  // Encoding forced by Reopen with Encoding for the next load, or empty.
  std::string reopen_forced_;
  // UTF-16 documents: write a byte order mark on save.
  bool bom_{false};
  // BOM state that matches the bytes last loaded or successfully saved.
  bool saved_bom_{false};
  // Opened as Latin-1 because the bytes were not valid UTF-8.
  bool latin1_fallback_{false};
  long long invalid_utf8_offset_{-1};
  // Display-only line breaks inserted into very long lines (round 9 E-2).
  // Their source kind is 'v' and save writes no bytes for them.
  std::size_t virtual_breaks_{0};
  Gtk::RadioMenuItem* open_utf8_item_{nullptr};
  Gtk::RadioMenuItem* open_latin1_item_{nullptr};

  std::string file_path_;
  std::string encoding_{"UTF-8"};
  // Encoding that matches the bytes last loaded or successfully saved.
  std::string saved_encoding_{"UTF-8"};
  bool encoding_dirty_{false};
  // Menu preference for the next Open. Independent of the document encoding.
  // Auto-detected Latin-1 on one file does not change this. An explicit
  // Text menu choice does.
  std::string open_charset_{"UTF-8"};
  bool prefer_utf8_{true};
  NewlineStyle newline_style_{NewlineStyle::Lf};
  NewlineStyle saved_newline_style_{NewlineStyle::Lf};
  // Per-line break recorded at load, paired with the UTF-8 line text.
  // Unchanged lines are written back with their own break.
  struct SourceLine {
    std::string text;
    char kind{0};
  };
  std::vector<SourceLine> source_lines_;
  // Snapshots of per-line endings, one per undoable edit, so undo/redo
  // puts each line's ending back. Cleared when the document is replaced.
  std::vector<std::vector<char>> ending_undo_;
  std::vector<std::vector<char>> ending_redo_;
  std::vector<char> pending_kinds_;
  bool have_pending_kinds_{false};
  bool ending_restore_{false};
  bool in_user_action_{false};
  bool ending_snapshotted_{false};
  // Undo-step coalescing: a snapshot pushed for an edit that GtkSourceView
  // merges into the previous undo step is dropped when the edit settles.
  void* ending_group_at_begin_{nullptr};
  bool ending_group_known_{false};
  void* ending_last_group_{nullptr};
  bool ending_last_group_known_{false};
  bool ending_action_snapshot_{false};
  bool ending_pre_snapshot_{false};
  bool ending_outside_snapshot_{false};
  bool force_replace_{false};
  std::string loaded_bytes_;
  Glib::ustring loaded_text_;
  bool loaded_bytes_valid_{false};
  bool have_file_id_{false};
  std::uint64_t file_dev_{0};
  std::uint64_t file_ino_{0};
  std::int64_t file_mtime_sec_{0};
  std::int64_t file_mtime_nsec_{0};
  // The loaded path is gone (ENOENT) or stat failed for another reason.
  // Close and quit must ask before dropping the buffer.
  bool file_missing_{false};
  bool file_unreadable_{false};
  bool opening_{false};
  bool accepting_cr_{false};
  bool swallow_insert_repeat_{false};
  std::string last_save_error_;
  std::string last_open_error_;
  std::string last_notice_;
  // Error dialogs actually raised. A stat failure must not raise one of
  // these and then repeat itself on the save question and on Save.
  int error_reports_{0};
  Glib::ustring last_error_primary_;
  Glib::ustring last_error_secondary_;
  // Set once the user has been told about the current stat failure, either
  // by the save question or by the one Save / reopen dialog. Later Save
  // and reopen calls for that same failure stay quiet.
  bool disk_error_noted_{false};
  // UTF-8 bytes and LF count in the buffer. Status "bytes" is the size
  // save_to_path would write, derived from these plus encoding and newlines.
  std::size_t utf8_bytes_{0};
  std::size_t newline_count_{0};
  std::size_t non_bmp_chars_{0};
  bool dirty_{false};
  bool seeding_{false};
  bool overwrite_{false};
  bool suppress_wrap_pref_{false};
  bool find_highlights_on_{false};
  int tab_width_{4};
  Pango::FontDescription font_desc_;
  bool font_user_chosen_{false};
  Glib::RefPtr<Gtk::CssProvider> font_css_;
  Glib::RefPtr<Gtk::TextTag> font_tag_;
  // Hides the part of a very long line that is outside the caret window so
  // typing does not shape the whole line. Wrap stays off.
  Glib::RefPtr<Gtk::TextTag> long_hidden_tag_;
  bool syncing_long_line_{false};
  bool long_line_present_{false};
  int long_window_line_{-1};
  bool long_window_dirty_{false};
  int long_window_begin_{0};
  int long_window_end_{0};
  std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
  int modal_depth_{0};
  struct PrimaryOwner {
    MainWindow* window{nullptr};
  };
  PrimaryOwner* primary_owner_{nullptr};
  Glib::RefPtr<Gsv::Buffer> primary_detached_buf_;
  std::uint64_t buffer_generation_{0};
  std::uint64_t find_match_seq_{0};
  std::shared_ptr<LoadState> load_;
  bool loading_{false};
  bool dropping_uris_{false};
  bool load_saved_editable_{true};
  Glib::RefPtr<Gdk::Cursor> load_watch_;
  // Timestamp of the last middle-button press. Later presses in the same
  // double- or triple-click do not insert again.
  std::uint32_t last_middle_paste_time_{0};
  // What the last save/close question would have focused, for tests.
  Glib::ustring last_prompt_primary_;
  Glib::ustring last_prompt_secondary_;
  Glib::ustring last_prompt_accept_;
  int last_prompt_default_{0};

  FindOptions find_opts_;
  Glib::RefPtr<Gtk::TextTag> find_tag_;
  // Pinned range for Search Selection Only (survives match reselection).
  Glib::RefPtr<Gtk::TextBuffer::Mark> sel_only_start_mark_;
  Glib::RefPtr<Gtk::TextBuffer::Mark> sel_only_end_mark_;
  bool sel_only_range_valid_{false};
  // Anchor for Extend Selection growth across successive Finds.
  Glib::RefPtr<Gtk::TextBuffer::Mark> extend_anchor_mark_;
  bool extend_anchor_valid_{false};
  // The needle from the last successful find, even if Extend Selection
  // has grown the visible selection past it.
  Glib::RefPtr<Gtk::TextBuffer::Mark> last_match_start_;
  Glib::RefPtr<Gtk::TextBuffer::Mark> last_match_end_;
  bool last_match_valid_{false};

  FindScan find_scan_;
  sigc::connection find_idle_;

  Glib::RefPtr<Gtk::PrintSettings> print_settings_;
  Glib::RefPtr<Gtk::PageSetup> page_setup_;
  // Char offsets where each page after the first begins.
  std::vector<int> print_page_breaks_;
  struct PrintSlice {
    Glib::RefPtr<Pango::Layout> layout;
    int row_begin{0};
    int row_end{0};
  };
  struct PrintPage {
    std::vector<PrintSlice> slices;
  };
  std::vector<PrintPage> print_pages_;
  int last_print_tab_pos_{0};
  bool print_tabs_in_pixels_{false};
};

}  // namespace lundukeedit

#endif
