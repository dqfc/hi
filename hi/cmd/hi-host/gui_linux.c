// The GTK 4 window of hi-host. Only functions of GTK 4.0 are used.
#include <gtk/gtk.h>
#include "gui_linux.h"
#include "_cgo_export.h"

static const char *title, *hint;
static GtkWidget *win, *list, *folder, *port, *problem;

static void show_error(char *err) {
	gtk_label_set_text(GTK_LABEL(problem), err ? err : "");
	gtk_widget_set_visible(problem, err != NULL);
	free(err);
}

static gboolean refresh(gpointer unused) {
	GtkWidget *row;
	while ((row = GTK_WIDGET(gtk_list_box_get_row_at_index(GTK_LIST_BOX(list), 0))))
		gtk_list_box_remove(GTK_LIST_BOX(list), row);
	hostList();
	return G_SOURCE_REMOVE;
}

// Rows are replaced from the main loop, never while one of them emits a signal.
static void done(char *err) {
	show_error(err);
	g_idle_add(refresh, NULL);
}

static void on_remove(GtkButton *b, gpointer p) { done(hostRemove(GPOINTER_TO_INT(p))); }

static gboolean on_switch(GtkSwitch *s, gboolean on, gpointer p) {
	done(hostSetRunning(GPOINTER_TO_INT(p), on));
	return TRUE; // refresh shows the result
}

static GtkWidget *text(const char *s, const char *class) {
	GtkWidget *l = gtk_label_new(s);
	gtk_label_set_xalign(GTK_LABEL(l), 0);
	if (class)
		gtk_widget_add_css_class(l, class);
	return l;
}

static GtkWidget *box(GtkOrientation o, int spacing, int margin) {
	GtkWidget *b = gtk_box_new(o, spacing);
	gtk_widget_set_margin_top(b, margin);
	gtk_widget_set_margin_bottom(b, margin);
	gtk_widget_set_margin_start(b, margin);
	gtk_widget_set_margin_end(b, margin);
	return b;
}

void ui_row(const char *dir, const char *url, const char *state, int number, int on) {
	GtkWidget *row = box(GTK_ORIENTATION_HORIZONTAL, 12, 8);
	GtkWidget *left = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *name = text(dir, NULL), *status = text(state, "dim-label");
	GtkWidget *link = gtk_link_button_new(url), *sw = gtk_switch_new();
	GtkWidget *rm = gtk_button_new_with_label("Remove"), *item = gtk_list_box_row_new();

	gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_START);
	gtk_widget_set_tooltip_text(name, dir);
	gtk_label_set_wrap(GTK_LABEL(status), TRUE);
	gtk_box_append(GTK_BOX(left), name);
	gtk_box_append(GTK_BOX(left), status);
	gtk_widget_set_hexpand(left, TRUE);
	gtk_widget_set_sensitive(link, on);
	gtk_widget_set_valign(link, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(sw, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(rm, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(sw, "Start or stop this site");
	gtk_widget_set_tooltip_text(rm, "Take this site off the list. The folder is kept.");
	gtk_switch_set_active(GTK_SWITCH(sw), on);
	g_signal_connect(sw, "state-set", G_CALLBACK(on_switch), GINT_TO_POINTER(number));
	g_signal_connect(rm, "clicked", G_CALLBACK(on_remove), GINT_TO_POINTER(number));

	gtk_box_append(GTK_BOX(row), left);
	gtk_box_append(GTK_BOX(row), link);
	gtk_box_append(GTK_BOX(row), sw);
	gtk_box_append(GTK_BOX(row), rm);
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(item), row);
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(item), FALSE);
	gtk_list_box_append(GTK_LIST_BOX(list), item);
}

static void on_add(GtkWidget *w, gpointer p) {
	gtk_spin_button_update(GTK_SPIN_BUTTON(port));
	char *err = hostAdd((char *)gtk_editable_get_text(GTK_EDITABLE(folder)),
		gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(port)));
	if (!err) {
		gtk_editable_set_text(GTK_EDITABLE(folder), "");
		gtk_spin_button_set_value(GTK_SPIN_BUTTON(port), hostNextPort());
	}
	done(err);
}

static void on_chosen(GtkNativeDialog *d, int response, gpointer p) {
	if (response == GTK_RESPONSE_ACCEPT) {
		GFile *f = gtk_file_chooser_get_file(GTK_FILE_CHOOSER(d));
		char *path = f ? g_file_get_path(f) : NULL;
		if (path)
			gtk_editable_set_text(GTK_EDITABLE(folder), path);
		g_free(path);
		g_clear_object(&f);
	}
	g_object_unref(d);
}

static void on_browse(GtkButton *b, gpointer p) {
	GtkFileChooserNative *d = gtk_file_chooser_native_new("Choose the folder of the site",
		GTK_WINDOW(win), GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER, "Choose", "Cancel");
	gtk_native_dialog_set_modal(GTK_NATIVE_DIALOG(d), TRUE);
	g_signal_connect(d, "response", G_CALLBACK(on_chosen), NULL);
	gtk_native_dialog_show(GTK_NATIVE_DIALOG(d));
}

static void activate(GtkApplication *app, gpointer unused) {
	if (win) { // hi-host was started a second time
		gtk_window_present(GTK_WINDOW(win));
		return;
	}
	win = gtk_application_window_new(app);
	gtk_window_set_title(GTK_WINDOW(win), title);
	char *err = hostOpen();
	if (err) {
		GtkWidget *l = text(err, "error");
		gtk_label_set_wrap(GTK_LABEL(l), TRUE);
		gtk_label_set_selectable(GTK_LABEL(l), TRUE);
		GtkWidget *b = box(GTK_ORIENTATION_VERTICAL, 0, 24);
		gtk_box_append(GTK_BOX(b), l);
		gtk_window_set_child(GTK_WINDOW(win), b);
		gtk_window_present(GTK_WINDOW(win));
		free(err);
		return;
	}
	gtk_window_set_default_size(GTK_WINDOW(win), 720, 420);

	list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
	gtk_list_box_set_show_separators(GTK_LIST_BOX(list), TRUE);
	GtkWidget *empty = text("No sites yet. Choose a folder below to serve it.", "dim-label");
	gtk_widget_set_margin_top(empty, 48);
	gtk_widget_set_margin_bottom(empty, 48);
	gtk_label_set_xalign(GTK_LABEL(empty), 0.5);
	gtk_list_box_set_placeholder(GTK_LIST_BOX(list), empty);
	GtkWidget *scroll = gtk_scrolled_window_new();
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), list);
	gtk_scrolled_window_set_has_frame(GTK_SCROLLED_WINDOW(scroll), TRUE);
	gtk_widget_set_vexpand(scroll, TRUE);

	folder = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(folder), "Folder");
	gtk_widget_set_hexpand(folder, TRUE);
	g_signal_connect(folder, "activate", G_CALLBACK(on_add), NULL);
	GtkWidget *browse = gtk_button_new_with_mnemonic("_Browse…");
	g_signal_connect(browse, "clicked", G_CALLBACK(on_browse), NULL);
	port = gtk_spin_button_new_with_range(1, 65535, 1);
	gtk_spin_button_set_value(GTK_SPIN_BUTTON(port), hostNextPort());
	GtkWidget *label = gtk_label_new_with_mnemonic("_Port");
	gtk_label_set_mnemonic_widget(GTK_LABEL(label), port);
	GtkWidget *add = gtk_button_new_with_mnemonic("_Add");
	gtk_widget_add_css_class(add, "suggested-action");
	g_signal_connect(add, "clicked", G_CALLBACK(on_add), NULL);

	GtkWidget *form = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_box_append(GTK_BOX(form), folder);
	gtk_box_append(GTK_BOX(form), browse);
	gtk_box_append(GTK_BOX(form), label);
	gtk_box_append(GTK_BOX(form), port);
	gtk_box_append(GTK_BOX(form), add);

	problem = text("", "error");
	gtk_label_set_wrap(GTK_LABEL(problem), TRUE);
	gtk_widget_set_visible(problem, FALSE);
	GtkWidget *note = text(hint, "dim-label");
	gtk_label_set_wrap(GTK_LABEL(note), TRUE);

	GtkWidget *all = box(GTK_ORIENTATION_VERTICAL, 12, 12);
	gtk_box_append(GTK_BOX(all), scroll);
	gtk_box_append(GTK_BOX(all), form);
	gtk_box_append(GTK_BOX(all), problem);
	gtk_box_append(GTK_BOX(all), note);
	gtk_window_set_child(GTK_WINDOW(win), all);
	refresh(NULL);
	gtk_widget_grab_focus(folder);
	gtk_window_present(GTK_WINDOW(win));
}

int ui_run(const char *t, const char *h) {
	title = t;
	hint = h;
	GtkApplication *app = gtk_application_new("network.hi.host", 0);
	g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
	int status = g_application_run(G_APPLICATION(app), 0, NULL);
	g_object_unref(app);
	return status;
}
