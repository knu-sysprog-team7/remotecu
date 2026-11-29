#ifndef RCUDA_TUI_THEME_H
#define RCUDA_TUI_THEME_H

#include <curses.h>
#include <stdlib.h>
#include <term.h>

enum theme_pair {
    THEME_BASE = 1, THEME_MUTED, THEME_EDGE, THEME_BAR, THEME_HEADER,
    THEME_STRIPE, THEME_ACCENT, THEME_SELECTED
};

static int theme_colors;

static void theme_init(void)
{
    if (getenv("NO_COLOR") || !has_colors() || start_color() == ERR)
        return;

    /* xterm indexed colors. Keep the terminal's palette intact. */
    int extended = COLORS >= 256;
    short background = extended ? 235 : COLOR_BLACK;
    short bar = extended ? 237 : COLOR_BLACK;
    short header = extended ? 239 : COLOR_WHITE;
    short stripe = extended ? 236 : COLOR_BLACK;
    short text = extended ? 255 : COLOR_WHITE;
    short muted = extended ? 250 : COLOR_WHITE;
    short edge = extended ? 244 : COLOR_WHITE;
    short amber = extended ? 215 : COLOR_YELLOW;

    theme_colors = init_pair(THEME_BASE, text, background) == OK &&
                   init_pair(THEME_MUTED, muted, background) == OK &&
                   init_pair(THEME_EDGE, edge, background) == OK &&
                   init_pair(THEME_BAR, text, bar) == OK &&
                   init_pair(THEME_HEADER, extended ? text : COLOR_BLACK, header) == OK &&
                   init_pair(THEME_STRIPE, text, stripe) == OK &&
                   init_pair(THEME_ACCENT, amber, background) == OK &&
                   init_pair(THEME_SELECTED, background, amber) == OK;
    if (theme_colors) {
        /* Erased cells may otherwise use the terminal's default background. */
        if (cur_term) back_color_erase = FALSE;
        bkgd(' ' | COLOR_PAIR(THEME_BASE));
    }
}

static void theme_erase(void)
{
    erase();
    cchar_t background;
    if (theme_colors &&
        setcchar(&background, L"\u00A0", A_NORMAL, THEME_BASE, NULL) == OK) {
        for (int row = 0; row < LINES; ++row)
            mvhline_set(row, 0, &background, COLS);
    }
}

static chtype theme_style(enum theme_pair pair)
{
    if (theme_colors) return COLOR_PAIR(pair);
    if (pair == THEME_SELECTED || pair == THEME_HEADER || pair == THEME_BAR)
        return A_REVERSE;
    return A_NORMAL;
}

/* Give secondary text an explicit gray so it stays legible. */
static chtype theme_text(chtype style)
{
    if (style & A_DIM) return (style & ~A_DIM) | theme_style(THEME_MUTED);
    return style;
}

#endif
