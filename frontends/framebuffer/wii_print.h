/* Printing the current page to a network printer (Wii). */
#ifndef NETSURF_FB_WII_PRINT_H
#define NETSURF_FB_WII_PRINT_H

struct gui_window;
struct fbtk_widget_s;

/**
 * Show the print screen for a window: printer selector and settings.
 *
 * \param gw       the window whose page is printed
 * \param root     the toolkit's root widget
 * \param save_pdf what "Save as PDF" runs, or NULL to leave it out
 */
void wii_print_show(struct gui_window *gw, struct fbtk_widget_s *root,
		void (*save_pdf)(struct gui_window *gw));

#endif
