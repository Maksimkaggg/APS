#include <stdint.h>
#include "platform.h"

/*
 * Minimal two-player air hockey for the MPSU APS VGA/PS2 platform.
 * VGA: 80x30 text cells. Four character/color bytes are packed into one
 * 32-bit BRAM word, matching vgachargen's byte-select implementation.
 *
 * BLUE (bottom): W A S D
 * RED  (top):    arrow keys
 * SPACE: pause/resume
 * BACKSPACE: reset scores and restart the match at any time
 * R: restart after game over
 */

#define SCREEN_W 80
#define SCREEN_H 30

#define FIELD_L 14
#define FIELD_R 65
#define FIELD_T 5
#define FIELD_B 24
#define MID_Y 14

#define GOAL_L 35
#define GOAL_R 44
#define GOAL_POST_L 34
#define GOAL_POST_R 45

#define PADDLE_HALF 3
#define WIN_SCORE 5

/* color_map byte: [7:4] foreground, [3:0] background */
#define C_WHITE  0xF0u
#define C_BLUE   0xB0u
#define C_RED    0xC0u
#define C_YELLOW 0xE0u
#define C_GREEN  0xA0u
#define C_DARK   0x80u

#define K_W       (1u << 0)
#define K_A       (1u << 1)
#define K_S       (1u << 2)
#define K_D       (1u << 3)
#define K_UP      (1u << 4)
#define K_LEFT    (1u << 5)
#define K_DOWN    (1u << 6)
#define K_RIGHT   (1u << 7)
#define K_SPACE   (1u << 8)
#define K_RESTART (1u << 9)
#define K_RESET   (1u << 10)
#define K_BLUE_POWER (1u << 11)
#define K_RED_POWER  (1u << 12)

#define FRAME_DELAY 90000u
#define PADDLE_MOVE_DIV 1u
#define PADDLE_STEP 2
#define BALL_VX_START 12
#define BALL_VY_START 24
#define BALL_COMPONENT_MAX 64

/* PS/2 interrupt state */
static volatile uint32_t key_state;
static volatile uint8_t break_pending;
static volatile uint8_t extended_pending;

/* Only one scanline is buffered: 80 characters + 80 colors = 160 bytes. */
static uint8_t line_chars[SCREEN_W];
static uint8_t line_colors[SCREEN_W];

static int32_t blue_x, blue_y;
static int32_t red_x, red_y;
static int32_t ball_x, ball_y;       /* Q4 fixed-point coordinates */
static int32_t ball_vx, ball_vy;
static uint32_t blue_score, red_score;
static int32_t serve_dir;
static uint8_t paused;
static uint8_t game_over;
static uint8_t blue_phase_ready; /* next hit on RED paddle passes through */
static uint8_t red_phase_ready;  /* next hit on BLUE paddle passes through */
static uint32_t frame_no;

static int32_t abs32(int32_t x) { return x < 0 ? -x : x; }

static void line_put(int32_t x, uint8_t ch, uint8_t color)
{
    if (x >= 0 && x < SCREEN_W) {
        line_chars[x] = ch;
        line_colors[x] = color;
    }
}

static void line_text(int32_t x, const char *s, uint8_t color)
{
    while (*s && x < SCREEN_W) {
        line_put(x++, (uint8_t)*s++, color);
    }
}

static void line_number(int32_t x, uint32_t n, uint8_t color)
{
    /* Scores are limited to WIN_SCORE, so one digit is sufficient. */
    line_put(x, (uint8_t)('0' + n), color);
}

static void line_paddle(int32_t center, uint8_t color)
{
    int32_t x;
    for (x = center - PADDLE_HALF; x <= center + PADDLE_HALF; ++x)
        line_put(x, '=', color);
}

static void write_line_to_vga(uint32_t y)
{
    /* IMPORTANT:
     * Use the same byte-addressed access pattern as the known-working
     * Lab 14 VGA demo. The system-bus VGA bridge performs the byte-lane
     * selection for SB stores. Writing packed 32-bit words here bypassed
     * that path on this integration and left stale character codes on the
     * screen (seen as repeated 'P' glyphs). */
    uint32_t x;
    uint32_t base = y * SCREEN_W;

    for (x = 0; x < SCREEN_W; ++x) {
        vga.char_map[base + x] = line_chars[x];
        vga.color_map[base + x] = line_colors[x];
    }
}

static void draw_one_line(uint32_t y)
{
    uint32_t x;

    for (x = 0; x < SCREEN_W; ++x) {
        line_chars[x] = ' ';
        line_colors[x] = C_WHITE;
    }

    /* Simple scoreboard and instructions. */
    if (y == 0u) {
        line_text(31, "BLUE", C_BLUE);
        line_number(36, blue_score, C_BLUE);
        line_put(39, ':', C_WHITE);
        line_number(42, red_score, C_RED);
        line_text(45, "RED", C_RED);
    } else if (y == 1u) {
        line_text(34, "FIRST TO 5", C_YELLOW);
    } else if (y == 2u) {
        line_text(8, "BLUE: W A S D", C_BLUE);
        line_text(55, "RED: ARROWS", C_RED);
    } else if (y == 3u) {
        line_text(32, "BACKSPACE: RESET", C_YELLOW);
        /* Secret powers are not advertised; their indicators appear only
         * after a player arms the one-shot ability. */
        if (blue_phase_ready) line_text(4, "BLUE PHASE", C_GREEN);
        if (red_phase_ready) line_text(62, "RED PHASE", C_GREEN);
    }

    /* Goal labels sit just outside the rink. */
    if (y == 4u) line_text(35, "BLUE GOAL", C_BLUE);
    if (y == 25u) line_text(35, "RED GOAL", C_RED);

    /* Rink side walls. */
    if (y >= FIELD_T && y <= FIELD_B) {
        line_put(FIELD_L, '|', C_WHITE);
        line_put(FIELD_R, '|', C_WHITE);
    }

    /* Top and bottom walls, with a clear opening for each goal. */
    if (y == FIELD_T || y == FIELD_B) {
        for (x = FIELD_L; x <= FIELD_R; ++x) {
            if (x < GOAL_L || x > GOAL_R)
                line_put(x, '-', C_WHITE);
        }
        line_put(GOAL_POST_L, '+', C_YELLOW);
        line_put(GOAL_POST_R, '+', C_YELLOW);
    }

    /* Center line and center mark. */
    if (y == MID_Y) {
        for (x = FIELD_L + 2; x < FIELD_R; x += 2)
            line_put(x, '.', C_DARK);
        line_put(40, '+', C_YELLOW);
    }

    /* Identical paddles; only their colors differ. */
    if ((int32_t)y == red_y) line_paddle(red_x, C_RED);
    if ((int32_t)y == blue_y) line_paddle(blue_x, C_BLUE);

    /* Puck: a single bright O. */
    if ((int32_t)y == (ball_y >> 4))
        line_put(ball_x >> 4, 'O', C_YELLOW);

    if (paused && y == 15u) line_text(36, "PAUSED", C_YELLOW);

    if (game_over && y == 15u) {
        if (blue_score >= WIN_SCORE)
            line_text(34, "BLUE WINS!", C_BLUE);
        else
            line_text(34, "RED WINS!", C_RED);
    }
    if (game_over && y == 17u)
        line_text(29, "PRESS R TO PLAY AGAIN", C_YELLOW);

    write_line_to_vga(y);
}

static void draw_frame(void)
{
    uint32_t y;
    for (y = 0; y < SCREEN_H; ++y)
        draw_one_line(y);
}

/* Redraw only rows containing moving objects. The rink and its labels are
 * reconstructed by draw_one_line(), so old object positions are erased too. */
static void mark_row(uint32_t *mask, int32_t y)
{
    if (y >= 0 && y < SCREEN_H)
        *mask |= (1u << (uint32_t)y);
}

static void draw_dirty_rows(uint32_t mask)
{
    uint32_t y;
    for (y = 0; y < SCREEN_H; ++y) {
        if (mask & (1u << y))
            draw_one_line(y);
    }
}

static void reset_positions(void)
{
    blue_x = 40;
    blue_y = 21;
    red_x = 40;
    red_y = 8;
    ball_x = 40 << 4;
    ball_y = 14 << 4;
    ball_vx = (serve_dir > 0) ? BALL_VX_START : -BALL_VX_START;
    ball_vy = (serve_dir > 0) ? BALL_VY_START : -BALL_VY_START;
    blue_phase_ready = 0u;
    red_phase_ready = 0u;
    serve_dir = -serve_dir;
}

static void reset_game(void)
{
    blue_score = 0;
    red_score = 0;
    paused = 0;
    game_over = 0;
    frame_no = 0;
    serve_dir = 1;
    reset_positions();
    draw_frame();
}

static void move_paddles(uint32_t keys)
{
    if (keys & K_A) blue_x -= PADDLE_STEP;
    if (keys & K_D) blue_x += PADDLE_STEP;
    if (keys & K_W) blue_y -= PADDLE_STEP;
    if (keys & K_S) blue_y += PADDLE_STEP;

    if (keys & K_LEFT) red_x -= PADDLE_STEP;
    if (keys & K_RIGHT) red_x += PADDLE_STEP;
    if (keys & K_UP) red_y -= PADDLE_STEP;
    if (keys & K_DOWN) red_y += PADDLE_STEP;

    if (blue_x < FIELD_L + PADDLE_HALF + 1) blue_x = FIELD_L + PADDLE_HALF + 1;
    if (blue_x > FIELD_R - PADDLE_HALF - 1) blue_x = FIELD_R - PADDLE_HALF - 1;
    if (blue_y < MID_Y + 2) blue_y = MID_Y + 2;
    if (blue_y > FIELD_B - 2) blue_y = FIELD_B - 2;

    if (red_x < FIELD_L + PADDLE_HALF + 1) red_x = FIELD_L + PADDLE_HALF + 1;
    if (red_x > FIELD_R - PADDLE_HALF - 1) red_x = FIELD_R - PADDLE_HALF - 1;
    if (red_y < FIELD_T + 2) red_y = FIELD_T + 2;
    if (red_y > MID_Y - 2) red_y = MID_Y - 2;
}

static int32_t accelerate_component(int32_t velocity)
{
    int32_t magnitude = abs32(velocity);
    if (magnitude == 0) return 0;

    /* Increase speed by 20 percent after every paddle bounce. Keep each
     * component bounded so the puck remains controllable and collisions
     * cannot skip the whole rink in one update. */
    magnitude = (magnitude * 6 + 2) / 5;
    if (magnitude > BALL_COMPONENT_MAX)
        magnitude = BALL_COMPONENT_MAX;

    return (velocity < 0) ? -magnitude : magnitude;
}

static uint8_t segment_hits_paddle(int32_t old_x, int32_t new_x,
                                   int32_t paddle_x, int32_t reach)
{
    int32_t swept_min = (old_x < new_x) ? old_x : new_x;
    int32_t swept_max = (old_x > new_x) ? old_x : new_x;
    int32_t paddle_center = paddle_x << 4;

    /* Test the whole horizontal movement segment, not only its endpoints.
     * This prevents a faster puck from tunnelling through a paddle. */
    return (uint8_t)(swept_max >= paddle_center - reach &&
                     swept_min <= paddle_center + reach);
}

static void bounce_from_paddle(int32_t paddle_x)
{
    int32_t dx = ball_x - (paddle_x << 4);

    /* Deflection depends on the impact point along the paddle. */
    if (dx < -40) ball_vx = -24;
    else if (dx < -16) ball_vx = -12;
    else if (dx > 40) ball_vx = 24;
    else if (dx > 16) ball_vx = 12;
    else ball_vx = 0;

    /* Near the left/right ends of the rink, bias the outgoing trajectory
     * back toward the centre. This avoids long, almost vertical rallies
     * trapped against a side wall. */
    if (paddle_x <= FIELD_L + 13) {
        if (paddle_x <= FIELD_L + 8) {
            if (ball_vx < 22) ball_vx = 22;
        } else if (ball_vx < 16) {
            ball_vx = 16;
        }
    } else if (paddle_x >= FIELD_R - 13) {
        if (paddle_x >= FIELD_R - 8) {
            if (ball_vx > -22) ball_vx = -22;
        } else if (ball_vx > -16) {
            ball_vx = -16;
        }
    }

    /* Both axes speed up on every genuine paddle bounce. */
    ball_vx = accelerate_component(ball_vx);
    ball_vy = accelerate_component(ball_vy);
}

/* Returns 1 exactly once when the puck crosses either goal line. */
static uint8_t update_ball(void)
{
    int32_t old_x = ball_x;
    int32_t old_y = ball_y;
    int32_t min_x = (FIELD_L + 1) << 4;
    int32_t max_x = (FIELD_R - 1) << 4;
    int32_t reach = (PADDLE_HALF + 1) << 4;
    int32_t red_plane = red_y << 4;
    int32_t blue_plane = blue_y << 4;
    int32_t goal_min = (GOAL_L - 1) << 4;
    int32_t goal_max = (GOAL_R + 1) << 4;

    ball_x += ball_vx;
    ball_y += ball_vy;

    /* Side walls. */
    if (ball_x < min_x) {
        ball_x = min_x;
        ball_vx = abs32(ball_vx);
    } else if (ball_x > max_x) {
        ball_x = max_x;
        ball_vx = -abs32(ball_vx);
    }

    /* Swept paddle collision: detect crossing the paddle row even when the
     * puck moves by more than one text cell in a single game tick. */
    if (ball_vy < 0 && old_y >= red_plane && ball_y <= red_plane &&
        segment_hits_paddle(old_x, ball_x, red_x, reach)) {
        if (blue_phase_ready) {
            /* BLUE power: the puck passes through the RED paddle once. */
            blue_phase_ready = 0u;
        } else {
            ball_y = (red_y + 1) << 4;
            ball_vy = abs32(ball_vy);
            bounce_from_paddle(red_x);
        }
    }

    if (ball_vy > 0 && old_y <= blue_plane && ball_y >= blue_plane &&
        segment_hits_paddle(old_x, ball_x, blue_x, reach)) {
        if (red_phase_ready) {
            /* RED power: the puck passes through the BLUE paddle once. */
            red_phase_ready = 0u;
        } else {
            ball_y = (blue_y - 1) << 4;
            ball_vy = -abs32(ball_vy);
            bounce_from_paddle(blue_x);
        }
    }

    /* Check an actual crossing of the goal line. A one-cell tolerance for
     * the puck radius prevents a fast puck from slipping past the opening. */
    if (old_y > (FIELD_T << 4) && ball_y <= (FIELD_T << 4)) {
        if (ball_x >= goal_min && ball_x <= goal_max) {
            ++blue_score;
            return 1;
        }
        ball_y = (FIELD_T + 1) << 4;
        ball_vy = abs32(ball_vy);
    }

    if (old_y < (FIELD_B << 4) && ball_y >= (FIELD_B << 4)) {
        if (ball_x >= goal_min && ball_x <= goal_max) {
            ++red_score;
            return 1;
        }
        ball_y = (FIELD_B - 1) << 4;
        ball_vy = -abs32(ball_vy);
    }

    return 0;
}

static void frame_wait(void)
{
    volatile uint32_t n;
    for (n = 0; n < FRAME_DELAY; ++n) {
        __asm__ volatile ("nop");
    }
}

/* Called by the existing startup/trap wrapper for each PS/2 interrupt. */
void int_handler(void)
{
    uint8_t code = (uint8_t)ps2_ptr->scan_code;
    uint32_t bit = 0u;

    /*
     * Acknowledge EVERY received PS/2 byte before processing it.
     * The PS/2 controller keeps its interrupt request asserted while the
     * unread-data flag is set. Reading scan_code alone does not clear that
     * flag in this platform; write 1 to the controller reset/ack register.
     *
     * This must also happen for E0 and F0 prefix bytes. Otherwise mret
     * returns directly into the still-pending interrupt and the main game
     * loop appears frozen.
     */
    *((volatile uint32_t *)((volatile uint8_t *)ps2_ptr + 0x24u)) = 1u;

    if (code == 0xE0u) {
        extended_pending = 1u;
        return;
    }
    if (code == 0xF0u) {
        break_pending = 1u;
        return;
    }

    if (extended_pending) {
        switch (code) {
            case 0x75u: bit = K_UP; break;
            case 0x6Bu: bit = K_LEFT; break;
            case 0x72u: bit = K_DOWN; break;
            case 0x74u: bit = K_RIGHT; break;
            default: break;
        }
    } else {
        switch (code) {
            case 0x1Du: bit = K_W; break;
            case 0x1Cu: bit = K_A; break;
            case 0x1Bu: bit = K_S; break;
            case 0x23u: bit = K_D; break;
            case 0x29u: bit = K_SPACE; break;
            case 0x2Du: bit = K_RESTART; break;
            case 0x66u: bit = K_RESET; break; /* Backspace */
            case 0x22u: bit = K_BLUE_POWER; break; /* X */
            /* Red power: support the common period and slash/question keys,
             * plus the ISO extra key immediately left of Right Shift. */
            case 0x49u:
            case 0x4Au:
            case 0x61u: bit = K_RED_POWER; break;
            default: break;
        }
    }

    if (bit) {
        if (break_pending) key_state &= ~bit;
        else key_state |= bit;
    }
    break_pending = 0u;
    extended_pending = 0u;
}

int main(void)
{
    uint32_t keys;
    uint32_t previous_keys = 0u;
    uint32_t dirty;
    int32_t old_blue_y, old_red_y, old_ball_row;
    uint32_t old_blue_score, old_red_score;
    uint8_t old_paused, old_game_over;
    uint8_t old_blue_phase, old_red_phase;
    uint8_t scored;

    reset_game();

    while (1) {
        keys = key_state;
        dirty = 0u;

        old_blue_y = blue_y;
        old_red_y = red_y;
        old_ball_row = ball_y >> 4;
        old_blue_score = blue_score;
        old_red_score = red_score;
        old_paused = paused;
        old_game_over = game_over;
        old_blue_phase = blue_phase_ready;
        old_red_phase = red_phase_ready;

        /* Backspace resets the whole match at any time, including while paused. */
        if ((keys & K_RESET) && !(previous_keys & K_RESET)) {
            reset_game();
            previous_keys = keys;
            frame_wait();
            continue;
        }

        if ((keys & K_SPACE) && !(previous_keys & K_SPACE))
            paused = (uint8_t)!paused;

        if (game_over && (keys & K_RESTART) && !(previous_keys & K_RESTART))
            reset_game();

        if (!paused && !game_over) {
            /* Secret one-shot powers: X arms BLUE to pass through RED's
             * paddle on the next contact; the key beside Right Shift (or
             * period/slash on other layouts) does the reverse for RED. */
            if ((keys & K_BLUE_POWER) && !(previous_keys & K_BLUE_POWER))
                blue_phase_ready = 1u;
            if ((keys & K_RED_POWER) && !(previous_keys & K_RED_POWER))
                red_phase_ready = 1u;

            /* Move both paddles on every game update. Each held key moves
             * its paddle by two text cells per update for responsive control. */
            if ((frame_no % PADDLE_MOVE_DIV) == 0u)
                move_paddles(keys);

            scored = update_ball();
            if (scored) {
                if (blue_score >= WIN_SCORE || red_score >= WIN_SCORE)
                    game_over = 1u;
                /* Keep the puck visible in the middle after every goal. */
                reset_positions();
            }
        }

        /* Erase old object positions and draw their new positions. */
        mark_row(&dirty, old_blue_y);
        mark_row(&dirty, blue_y);
        mark_row(&dirty, old_red_y);
        mark_row(&dirty, red_y);
        mark_row(&dirty, old_ball_row);
        mark_row(&dirty, ball_y >> 4);

        if (blue_score != old_blue_score || red_score != old_red_score)
            mark_row(&dirty, 0);
        if (paused != old_paused || game_over != old_game_over) {
            mark_row(&dirty, 15);
            mark_row(&dirty, 17);
        }
        if (blue_phase_ready != old_blue_phase ||
            red_phase_ready != old_red_phase)
            mark_row(&dirty, 3);

        draw_dirty_rows(dirty);
        previous_keys = keys;
        ++frame_no;
        frame_wait();
    }

    return 0;
}
