/* The device whose button icons a title shows: the last one used on port 0 (cellPad.c, cellPad_host_glyph_device).
 * In a header of its own, with no pad, OS or SDL in it, so tests/test_pad_glyph.c can run the rules.
 *
 * Each poll gives a sample: what the pad on port 0 is (its kind), its own buttons, sticks and triggers before the
 * keyboard is merged in, and whether a key or mouse button went down. pad_glyph_step says which device was used:
 *   - the pad, when one of its buttons goes down, or a stick or trigger goes past half way;
 *   - the touch screen's controls (Android), drawn as a PlayStation pad's buttons: PlayStation, when one of them goes
 *     down or their stick goes past half way, and the pad did nothing new in the same poll;
 *   - the keyboard and mouse, when a key or mouse button goes down and neither did anything new in the same poll (a
 *     tie goes to the pad);
 *   - otherwise the device stays as it was.
 * Only changes count: a button held down, a stick resting where it was (drift) or a trigger resting half down change
 * nothing, so a pad lying beside a player on the keyboard does not take the icons back. Mouse movement alone never
 * changes the device: a player with a pad may turn the camera with the mouse. Before anything is used, the device is
 * the pad on port 0, or the keyboard when there is none; while the touch controls show, it is the pad on port 0 or
 * PlayStation (a phone has no keyboard to show), and it follows a pad plugged in later. */
#ifndef PS3RECOMP_PAD_GLYPH_H
#define PS3RECOMP_PAD_GLYPH_H

enum {
    PAD_GLYPH_NONE = 0,        /* nothing known yet (or no user input is read) */
    PAD_GLYPH_KEYBOARD = 1,    /* keyboard and mouse */
    PAD_GLYPH_PLAYSTATION = 2, /* DualShock 3/4, DualSense */
    PAD_GLYPH_XBOX = 3,        /* XInput pads, and any pad of no known kind */
    PAD_GLYPH_NINTENDO = 4     /* Switch Pro, Joy-Cons */
};

#define PAD_GLYPH_STICK   64   /* a stick counts from half way out (of 128) */
#define PAD_GLYPH_TRIGGER 128  /* a trigger from half way down (of 255) */

typedef struct {
    int pad_kind;              /* PAD_GLYPH_PLAYSTATION, _XBOX or _NINTENDO for port 0's pad; PAD_GLYPH_NONE: none */
    unsigned pad_buttons;      /* the pad's own buttons (CELL_PAD_CTRL_* bits), before the keyboard */
    unsigned char lx, ly, rx, ry;  /* its sticks, 128 the centre */
    unsigned char l2, r2;      /* its triggers */
    int keys_fresh;            /* a bound key or a mouse button went down this poll */
    int touch_on;              /* the touch controls show (cellPad_host_touch); 0 on the desktop */
    unsigned touch_buttons;    /* their buttons (CELL_PAD_CTRL_* bits) */
    unsigned touch_far;        /* their sticks and triggers past the line, a bit each (pad_glyph_far_of) */
} PadGlyphSample;

typedef struct {
    int device;                /* PAD_GLYPH_*: the answer */
    unsigned prev_buttons;     /* the pad's buttons at the last poll */
    unsigned prev_far;         /* its sticks and triggers past the line at the last poll, a bit each */
    unsigned prev_touch;       /* the touch controls' buttons at the last poll */
    unsigned prev_touch_far;   /* their sticks and triggers past the line at the last poll */
    int guess;                 /* the device is the guess made before anything was used */
} PadGlyphState;

/* Two sticks and two triggers: which are past the line, a bit each. */
static unsigned pad_glyph_far_of(int lx, int ly, int rx, int ry, int l2, int r2)
{
    const int dx[4] = {lx - 128, ly - 128, rx - 128, ry - 128};
    unsigned past = 0;
    for (int i = 0; i < 4; i++)
        if (dx[i] >= PAD_GLYPH_STICK || dx[i] <= -PAD_GLYPH_STICK) past |= 1u << i;
    if (l2 >= PAD_GLYPH_TRIGGER) past |= 1u << 4;
    if (r2 >= PAD_GLYPH_TRIGGER) past |= 1u << 5;
    return past;
}

static unsigned pad_glyph_far(const PadGlyphSample* s)
{
    return pad_glyph_far_of(s->lx, s->ly, s->rx, s->ry, s->l2, s->r2);
}

/* One poll's sample in; the device after it out (also in st->device). */
static int pad_glyph_step(PadGlyphState* st, const PadGlyphSample* s)
{
    const int pad = s->pad_kind != PAD_GLYPH_NONE;
    const unsigned buttons = pad ? s->pad_buttons : 0;
    const unsigned past = pad ? pad_glyph_far(s) : 0;
    const int pad_new = pad && ((buttons & ~st->prev_buttons) || (past & ~st->prev_far));
    st->prev_buttons = buttons;
    st->prev_far = past;
    const unsigned touch = s->touch_on ? s->touch_buttons : 0, touch_far = s->touch_on ? s->touch_far : 0;
    const int touch_new = (touch & ~st->prev_touch) || (touch_far & ~st->prev_touch_far);
    st->prev_touch = touch;
    st->prev_touch_far = touch_far;
    if (pad_new || touch_new || s->keys_fresh) {
        st->device = pad_new ? s->pad_kind : touch_new ? PAD_GLYPH_PLAYSTATION : PAD_GLYPH_KEYBOARD;
        st->guess = 0;
    } else if (st->device == PAD_GLYPH_NONE || (st->guess && s->touch_on)) {
        st->device = pad ? s->pad_kind : s->touch_on ? PAD_GLYPH_PLAYSTATION : PAD_GLYPH_KEYBOARD;
        st->guess = 1;
    }
    return st->device;
}

#endif
