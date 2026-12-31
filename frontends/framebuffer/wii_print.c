/*
 * Printing on the Wii: a screen with a printer selector and the job's
 * settings, and the page rendered off screen at the printer's resolution,
 * a band at a time.
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libnsfb.h>
#include <libnsfb_event.h>
#include <libnsfb_plot.h>

#include <input_printer.h>

#include "utils/errors.h"
#include "utils/log.h"
#include "netsurf/browser_window.h"
#include "netsurf/content.h"
#include "netsurf/plotters.h"

#include "framebuffer/gui.h"
#include "framebuffer/fbtk.h"
#include "framebuffer/framebuffer.h"
#include "framebuffer/schedule.h"
#include "framebuffer/wii_print.h"

#define BAND_CSS 48 /* page rows (in CSS pixels) rendered at once */
#define MAX_PAGES 30
#define ROW_W 440
#define ROW_H 26
#define ROW_STEP 30

enum { B_PRINT = PRN_ITEMS, B_SEARCH, B_PDF, B_CLOSE, B_COUNT };

static struct {
	struct gui_window *gw;
	fbtk_widget_t *root;
	void (*save_pdf)(struct gui_window *gw);
	fbtk_widget_t *window, *row[B_COUNT], *status;
	int pending; /* the button to act on once the screen is up to date */
	bool address_added;
	char address[32];
} ui;

static PRN_Dialog dlg; /* found printers and settings last until exit */
static bool dlg_used;

/* the page being printed */
struct job {
	struct hlcache_handle *content;
	int width, height;    /* of the page, CSS pixels */
	int paper_w, paper_h; /* device pixels */
	int margin;
	float scale;
	int page_css; /* page rows on each sheet */
	nsfb_t *band;
	int band_start; /* first CSS row in the band, or -1 */
	uint8_t *pixels;
	int stride;
};

static void status(const char *text)
{
	fbtk_set_text(ui.status, text);
	fbtk_redraw(ui.root);
}

static void labels(void)
{
	char line[96];
	for (int i = 0; i < PRN_ITEMS; i++) {
		PRN_DialogText(&dlg, i, line, sizeof(line));
		fbtk_set_text(ui.row[i], line);
	}
}

static bool render_band(struct job *j, int start)
{
	struct redraw_context ctx = {
		.interactive = false,
		.background_images = true,
		.plot = &fb_plotters
	};
	struct content_redraw_data data = {
		.x = 0,
		.y = -start,
		.width = j->width,
		.height = j->height,
		.background_colour = 0xffffff,
		.scale = j->scale,
		.repeat_x = false,
		.repeat_y = false
	};
	struct rect clip;
	nsfb_bbox_t all;
	nsfb_t *screen;
	int w, h;

	nsfb_get_geometry(j->band, &w, &h, NULL);
	all.x0 = 0;
	all.y0 = 0;
	all.x1 = w;
	all.y1 = h;
	clip.x0 = 0;
	clip.y0 = 0;
	clip.x1 = w;
	clip.y1 = h;

	screen = framebuffer_set_surface(j->band);
	nsfb_plot_set_clip(j->band, &all);
	nsfb_plot_rectangle_fill(j->band, &all, 0xffffffff);
	content_redraw(j->content, &data, &clip, &ctx);
	framebuffer_set_surface(screen);
	j->band_start = start;
	return true;
}

static int print_row(void *user, int page, int y, uint8_t *rgb, int width)
{
	struct job *j = user;
	int row = y - j->margin; /* on the printable area */
	int css, band, local, w, h;

	memset(rgb, 255, (size_t)width * 3);
	if (row < 0 || y >= j->paper_h - j->margin)
		return 0;
	css = (int)(row / j->scale);
	if (css >= j->page_css)
		return 0;
	css += page * j->page_css;
	if (css >= j->height)
		return 0;
	band = css - css % BAND_CSS;
	if (band != j->band_start && !render_band(j, band))
		return 1;
	/* this row's place in the band, exact for every band */
	local = row + (int)(page * j->page_css * j->scale + 0.5f) -
			(int)(band * j->scale + 0.5f);
	nsfb_get_geometry(j->band, &w, &h, NULL);
	if (local < 0)
		local = 0;
	if (local >= h)
		local = h - 1;
	for (int x = 0; x < w && j->margin + x < width; x++) {
		const uint32_t c = *(const uint32_t *)(const void *)
				(j->pixels + local * j->stride + x * 4);
		uint8_t *out = rgb + (j->margin + x) * 3;
		/* the plotters take 0xAABBGGRR colours; XBGR8888 keeps them */
		out[0] = c & 0xff;
		out[1] = (c >> 8) & 0xff;
		out[2] = (c >> 16) & 0xff;
	}
	return 0;
}

/* sizes the page for the chosen paper; returns the number of sheets */
static int lay_out(struct job *j)
{
	int pages;

	PRN_DialogPageSize(&dlg, &j->paper_w, &j->paper_h);
	j->margin = j->paper_w / 20;
	j->scale = (float)(j->paper_w - 2 * j->margin) / j->width;
	j->page_css = (int)((j->paper_h - 2 * j->margin) / j->scale);
	if (j->page_css < 1)
		j->page_css = 1;
	pages = (j->height + j->page_css - 1) / j->page_css;
	if (pages < 1)
		pages = 1;
	return pages > MAX_PAGES ? MAX_PAGES : pages;
}

static bool measure(struct job *j)
{
	memset(j, 0, sizeof(*j));
	j->content = browser_window_get_content(ui.gw->bw);
	if (j->content == NULL)
		return false;
	j->width = content_get_width(j->content);
	j->height = content_get_height(j->content);
	return j->width > 0 && j->height > 0;
}

static void update_pages(void)
{
	struct job j;
	dlg.pages = measure(&j) ? lay_out(&j) : 1;
	if (dlg.page >= dlg.pages)
		dlg.page = 0;
}

static void print_page_now(void)
{
	struct job j;
	int band_w, band_h, err;

	if (!dlg.count) {
		status("Choose a printer first.");
		return;
	}
	if (!measure(&j)) {
		status("There is no page to print.");
		return;
	}
	dlg.pages = lay_out(&j);
	band_w = (int)(j.width * j.scale + 0.5f);
	band_h = (int)(BAND_CSS * j.scale) + 2;
	j.band_start = -1;
	j.band = nsfb_new(NSFB_SURFACE_RAM);
	if (j.band == NULL ||
	    nsfb_set_geometry(j.band, band_w, band_h, NSFB_FMT_XBGR8888) == -1 ||
	    nsfb_init(j.band) == -1 ||
	    nsfb_get_buffer(j.band, &j.pixels, &j.stride) == -1) {
		if (j.band != NULL)
			nsfb_free(j.band);
		status("Out of memory.");
		return;
	}
	status("Printing...");
	err = PRN_DialogPrint(&dlg, print_row, &j);
	nsfb_free(j.band);
	NSLOG(netsurf, INFO, "print: %d (IPP %d)", err, PRN_LastStatus());
	status(PRN_ErrorText(err));
}

static void search(void)
{
	status("Looking for printers...");
	if (PRN_DialogSearch(&dlg, 4000) <= 0)
		status("No printer found. Type its IP address above.");
	else
		status("");
	update_pages();
	labels();
	fbtk_redraw(ui.root);
}

static void close_screen(void)
{
	unmap_osk();
	fbtk_destroy_widget(ui.window);
	ui.window = NULL;
	fbtk_set_focus(ui.gw->browser);
	fbtk_request_redraw(ui.root);
}

/* runs from the scheduler: outside the widgets' own event handlers */
static void act(void *unused)
{
	int what = ui.pending;
	(void)unused;

	if (ui.window == NULL)
		return;
	if (ui.address_added) {
		ui.address_added = false;
		unmap_osk();
		status("Asking the printer...");
		status(PRN_DialogAdd(&dlg, ui.address) == PRN_OK ?
				"" : "Type an address like 192.168.1.20");
		update_pages();
		labels();
	} else if (what == B_PRINT) {
		print_page_now();
	} else if (what == B_SEARCH) {
		dlg.count = 0;
		dlg.sel = 0;
		search();
	} else if (what == B_PDF) {
		void (*save)(struct gui_window *) = ui.save_pdf;
		status("Saving the PDF...");
		save(ui.gw);
		status("Saved to sd:/apps/netsurf/netsurf.pdf");
	} else if (what == B_CLOSE) {
		close_screen();
		return;
	}
	fbtk_redraw(ui.root);
}

static int click(fbtk_widget_t *widget, fbtk_callback_info *cbi)
{
	int i = 0;

	if (cbi->event->type != NSFB_EVENT_KEY_UP)
		return 1;
	while (i < B_COUNT && ui.row[i] != widget)
		i++;
	if (i < PRN_ITEMS) {
		PRN_DialogChange(&dlg, i, 1);
		update_pages();
		labels();
		fbtk_request_redraw(ui.window);
	} else if (i < B_COUNT) {
		ui.pending = i;
		framebuffer_schedule(10, act, NULL);
	}
	return 1;
}

static int address_entered(void *pw, char *text)
{
	(void)pw;
	snprintf(ui.address, sizeof(ui.address), "%s", text);
	ui.address_added = true;
	framebuffer_schedule(10, act, NULL);
	return 0;
}

static fbtk_widget_t *button(int x, int y, const char *text)
{
	fbtk_widget_t *w = fbtk_create_text_button(ui.window, x, y, ROW_W,
			ROW_H, FB_COLOUR_WHITE, FB_COLOUR_BLACK, click, NULL);
	fbtk_set_text(w, text);
	return w;
}

void wii_print_show(struct gui_window *gw, fbtk_widget_t *root,
		void (*save_pdf)(struct gui_window *gw))
{
	fbtk_widget_t *title, *label, *field;
	int width, height, x, y = 10;

	if (ui.window != NULL)
		return;
	width = fbtk_get_width(root);
	height = fbtk_get_height(root);
	x = (width - ROW_W) / 2;

	if (!dlg_used) {
		PRN_DialogInit(&dlg, 1, 0);
		dlg_used = true;
	}
	memset(&ui, 0, sizeof(ui));
	ui.gw = gw;
	ui.root = root;
	ui.save_pdf = save_pdf;
	ui.window = fbtk_create_window(root, 0, 0, width, height,
			FB_FRAME_COLOUR);

	title = fbtk_create_text(ui.window, x, y, ROW_W, ROW_H,
			FB_FRAME_COLOUR, FB_COLOUR_BLACK, false);
	fbtk_set_text(title, "Print this page");
	y += ROW_STEP;

	/* first, so the on screen keyboard does not cover it */
	label = fbtk_create_text(ui.window, x, y, 160, ROW_H,
			FB_FRAME_COLOUR, FB_COLOUR_BLACK, false);
	fbtk_set_text(label, "Add by IP address:");
	field = fbtk_create_writable_text(ui.window, x + 168, y, ROW_W - 168,
			ROW_H, FB_COLOUR_WHITE, FB_COLOUR_BLACK, true,
			address_entered, NULL);
	fbtk_set_text(field, "");
	y += ROW_STEP + 6;

	for (int i = 0; i < PRN_ITEMS; i++, y += ROW_STEP)
		ui.row[i] = button(x, y, "");
	y += 6;
	ui.row[B_PRINT] = button(x, y, "Print");
	y += ROW_STEP;
	ui.row[B_SEARCH] = button(x, y, "Search again");
	y += ROW_STEP;
	if (save_pdf != NULL) {
		ui.row[B_PDF] = button(x, y, "Save as PDF on the SD card");
		y += ROW_STEP;
	}
	ui.row[B_CLOSE] = button(x, y, "Close");
	y += ROW_STEP;
	ui.status = fbtk_create_text(ui.window, x, y, ROW_W, ROW_H,
			FB_FRAME_COLOUR, FB_COLOUR_BLACK, false);
	fbtk_set_text(ui.status, "");

	update_pages();
	labels();
	fbtk_redraw(root);
	if (!dlg.count)
		search();
}
