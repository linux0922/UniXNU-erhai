/* Temporary text over the retained GOP scanout mapping. Only the S9 worker draws it. */
enum { S9_SCALE = 2, S9_CHARS = 75, S9_W = 6 * S9_SCALE * S9_CHARS, S9_H = 12 * S9_SCALE };
enum { S9_PANEL_ROWS = 15 };
static uintptr_t s9_scanout;
static unsigned s9_stride;
static unsigned s9_visible_rows;
static uint32_t s9_saved[S9_PANEL_ROWS][S9_H][S9_W], s9_painted[S9_PANEL_ROWS][S9_H][S9_W];

static void
erhai_s9_show_row(uintptr_t base, unsigned row, const char *message)
{
    const unsigned x0 = 24, y0 = 90 + row * S9_H;
    const bool visible = row < s9_visible_rows;
    bool end = false;
    for (unsigned col = 0; col < S9_CHARS; ++col) {
        unsigned char c = !message || end ? ' ' : (unsigned char)message[col];
        if (c == 0 || c == '\n') { end = true; c = ' '; }
        if (c < 32 || c > 126) c = '?';
        uint64_t bits = font[c - 32];
        for (unsigned y = 0; y < S9_H; ++y) {
            const unsigned gy = y / S9_SCALE;
            const unsigned scan = (unsigned)((gy < 6 ? bits >> 32 : bits & 0xffffffff) >> ((gy % 6) * 5));
            volatile uint32_t *line = (volatile uint32_t *)base + (y + y0) * s9_stride + x0;
            for (unsigned dx = 0; dx < 6 * S9_SCALE; ++dx) {
                unsigned x = col * 6 * S9_SCALE + dx;
                uint32_t current = line[x];
                if (!message) {
                    if (visible && current == s9_painted[row][y][x]) line[x] = s9_saved[row][y][x];
                } else {
                    if (!visible || current != s9_painted[row][y][x]) s9_saved[row][y][x] = current;
                    unsigned gx = dx / S9_SCALE;
                    uint32_t pixel = gx < 5 && ((scan >> gx) & 1) ? 0xffffffff : 0xff172238;
                    if (current != pixel) line[x] = pixel;
                    s9_painted[row][y][x] = pixel;
                }
            }
        }
    }
}

void
erhai_s9_desktop_panel(const char *const *rows, unsigned count)
{
    const uintptr_t base = __atomic_load_n(&s9_scanout, __ATOMIC_ACQUIRE);
    if (!base || panic_state || count > S9_PANEL_ROWS) return;
    for (unsigned row = 0; row < count || row < s9_visible_rows; ++row)
        erhai_s9_show_row(base, row, row < count ? rows[row] : NULL);
    s9_visible_rows = count;
    barrier();
}

void
erhai_s9_desktop_banner(const char *message)
{
    erhai_s9_desktop_panel(&message, message ? 1 : 0);
}

/* Draw before the USB access so the last checkpoint survives a system freeze. */
void
erhai_usb_core_screen(const char *message)
{
    const uintptr_t base = __atomic_load_n(&s9_scanout, __ATOMIC_ACQUIRE);
    if (!base || panic_state) return;
    const unsigned x0 = 24, y0 = 118;
    bool end = false;
    for (unsigned col = 0; col < 43; ++col) {
        unsigned char c = end ? ' ' : (unsigned char)message[col];
        if (!c) { end = true; c = ' '; }
        if (c < 32 || c > 126) c = '?';
        uint64_t bits = font[c - 32];
        for (unsigned y = 0; y < S9_H; ++y) {
            unsigned gy = y / S9_SCALE;
            unsigned scan = (unsigned)((gy < 6 ? bits >> 32 : bits & 0xffffffff) >> ((gy % 6) * 5));
            volatile uint32_t *line = (volatile uint32_t *)base + (y + y0) * s9_stride + x0;
            for (unsigned dx = 0; dx < 6 * S9_SCALE; ++dx) {
                unsigned gx = dx / S9_SCALE;
                line[col * 6 * S9_SCALE + dx] = gx < 5 && ((scan >> gx) & 1) ? 0xffffffff : 0xff442c17;
            }
        }
    }
    barrier();
}
