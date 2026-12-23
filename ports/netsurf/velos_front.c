/* What NetSurf's framebuffer front end takes from VEL OS's desktop (M34a): the clipboard all programs share and the
 * file dialog downloads are saved with, both libvui's. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <velos/vui.h>
#include <velos/wm.h>

#include "utils/errors.h"
#include "netsurf/clipboard.h"
#include "netsurf/download.h"
#include "desktop/download.h"

#include "framebuffer/clipboard.h"
#include "framebuffer/velos_front.h"

static void clipboard_get(char **buffer, size_t *length)
{
	*buffer = vui_clipboard_get();
	*length = strlen(*buffer);
}

static void clipboard_set(const char *buffer, size_t length,
		nsclipboard_styles styles[], int n_styles)
{
	char *text = strndup(buffer, length);

	(void)styles, (void)n_styles;
	if (text != NULL)
		vui_clipboard_set(text);
	free(text);
}

static struct gui_clipboard_table clipboard_table = {
	.get = clipboard_get,
	.set = clipboard_set,
};

struct gui_clipboard_table *framebuffer_clipboard_table = &clipboard_table;

struct gui_download_window {
	struct download_context *ctx;
	int fd; /* -1 after a failed write, which was told then */
	char path[PATH_MAX];
};

static void notify(const char *what, const char *path)
{
	const char *name = strrchr(path, '/');
	char text[41];

	snprintf(text, sizeof(text), "%s %s", what, name ? name + 1 : path);
	wm_send(WM_REQ_NOTIFY, 0, text);
}

static void chosen(const char *path, void *ctx)
{
	snprintf(ctx, PATH_MAX, "%s", path);
}

/* The file dialog runs its own loop: the pages wait until it closes, and so does the download's server. */
static struct gui_download_window *download_create(struct download_context *ctx,
		struct gui_window *parent)
{
	struct gui_download_window *dw = calloc(1, sizeof(*dw));
	const char *home = getenv("HOME");
	const char *name = download_context_get_filename(ctx);
	const char *slash = strrchr(name, '/'); /* the server chose it */
	char dir[PATH_MAX];
	vui_window *dialog;

	(void)parent;
	if (dw == NULL)
		return NULL;
	snprintf(dir, sizeof(dir), "%s/Downloads", home ? home : "/tmp");
	mkdir(dir, 0755);
	dialog = vui_file_dialog("Save the download as", true, dir, NULL, chosen, dw->path);
	if (dialog != NULL) {
		vui_file_dialog_name(dialog, slash ? slash + 1 : name);
		vui_run(dialog);
		vui_window_close(dialog);
	}
	if (dw->path[0] == '\0') { /* cancelled */
		free(dw);
		return NULL;
	}
	dw->ctx = ctx;
	dw->fd = open(dw->path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (dw->fd < 0) {
		notify("Cannot write", dw->path);
		free(dw);
		return NULL;
	}
	return dw;
}

static void download_end(struct gui_download_window *dw, const char *what)
{
	if (what != NULL)
		notify(what, dw->path);
	if (dw->fd >= 0)
		close(dw->fd);
	download_context_destroy(dw->ctx);
	free(dw);
}

static nserror download_data(struct gui_download_window *dw, const char *data,
		unsigned int size)
{
	while (size > 0 && dw->fd >= 0) {
		ssize_t n = write(dw->fd, data, size);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			/* not an error to the core, which would then never end this download: the rest is dropped */
			close(dw->fd);
			dw->fd = -1;
			unlink(dw->path);
			notify("Cannot write", dw->path);
			return NSERROR_OK;
		}
		data += n;
		size -= n;
	}
	return NSERROR_OK;
}

static void download_error(struct gui_download_window *dw, const char *error)
{
	(void)error;
	if (dw->fd >= 0)
		unlink(dw->path); /* half a file is no use */
	download_end(dw, dw->fd >= 0 ? "Download failed:" : NULL);
}

static void download_done(struct gui_download_window *dw)
{
	download_end(dw, dw->fd >= 0 ? "Saved" : NULL);
}

static struct gui_download_table download_table = {
	.create = download_create,
	.data = download_data,
	.error = download_error,
	.done = download_done,
};

struct gui_download_table *framebuffer_download_table = &download_table;
