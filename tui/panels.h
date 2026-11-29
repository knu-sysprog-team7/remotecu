#ifndef RCUDA_TUI_PANELS_H
#define RCUDA_TUI_PANELS_H

#include "theme.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

enum palette { BORDER = 1, SUCCESS, WAITING, FAILURE, BANNER, SELECTED, HEADING };

static chtype color(int pair)
{
    switch (pair) {
    case BORDER: return theme_style(THEME_MUTED);
    case SUCCESS: return A_BOLD;
    case WAITING: return theme_style(THEME_ACCENT);
    case FAILURE: return A_BOLD | theme_style(THEME_ACCENT);
    case BANNER: return theme_style(THEME_BAR);
    case SELECTED: return A_BOLD | theme_style(THEME_SELECTED);
    case HEADING: return A_BOLD | theme_style(THEME_HEADER);
    default: return A_NORMAL;
    }
}

static void write_at(int row, int col, int width, chtype style, const char *format, ...)
{
    if (width <= 0 || row < 0 || row >= LINES || col < 0 || col >= COLS) return;
    if (width > COLS - col - 1) width = COLS - col - 1;
    if (width <= 0) return;
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    attrset((int)theme_text(style));
    mvaddnstr(row, col, text, width);
    attrset(A_NORMAL);
}

static void band(int row, int col, int width, chtype style)
{
    if (width <= 0 || row < 0 || row >= LINES) return;
    attrset((int)theme_text(style));
    mvhline(row, col, ' ', width);
    attrset(A_NORMAL);
}

/* Leave a one-cell margin around the panel contents. */
typedef struct { int y, x, h, w; } Panel;

static void draw_panel_border(Panel area, const char *label)
{
    int bottom = area.y + area.h - 1;
    int right = area.x + area.w - 1;
    attrset((int)theme_style(THEME_EDGE));
    mvhline(area.y, area.x + 1, ACS_HLINE, area.w - 2);
    mvhline(bottom, area.x + 1, ACS_HLINE, area.w - 2);
    mvvline(area.y + 1, area.x, ACS_VLINE, area.h - 2);
    mvvline(area.y + 1, right, ACS_VLINE, area.h - 2);
    mvaddch(area.y, area.x, ACS_ULCORNER);
    mvaddch(area.y, right, ACS_URCORNER);
    mvaddch(bottom, area.x, ACS_LLCORNER);
    mvaddch(bottom, right, ACS_LRCORNER);
    attrset(A_NORMAL);
    write_at(area.y, area.x + 1, area.w - 2, A_BOLD, " %s ", label);
}

static void card(Panel area, const char *label, int pair, const char *value)
{
    draw_panel_border(area, label);
    write_at(area.y + 1, area.x + 2, area.w - 4, A_BOLD | color(pair), "%s", value);
}

#endif
