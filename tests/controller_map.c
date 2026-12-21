/* Exercise the real PS5 DualSense / Saturn pad mapping logic in window.c
 * without requiring physical controller hardware. Built with -flto -fwhole-program. */
#define SDL_MAIN_HANDLED
#define main unused_frontend_main
#include "../runner/src/window.c"
#undef main

static int checks, failures;
static void check(int passed, const char *name)
{
    ++checks;
    if (!passed) { ++failures; fprintf(stderr, "FAIL %s\n", name); }
}

static void map_one(const pad_host_state *in, int layout, int analog,
                    int *l2_on, int *r2_on, uint8_t *lo, uint8_t *hi,
                    uint8_t *x, uint8_t *y, uint8_t *l, uint8_t *r)
{
    pad_map_host_to_saturn(in, layout, analog, l2_on, r2_on, lo, hi, x, y, l, r);
}

int main(void)
{
    pad_host_state st;
    uint8_t lo, hi, x, y, l, r;
    int l2_on, r2_on;

    /* 1. Layout 0: PS5 / Princess Crown (default) */
    memset(&st, 0, sizeof st);
    st.btn_a = 1; /* Cross -> Saturn C (Attack / Confirm / Talk) */
    lo = hi = 0; l2_on = r2_on = 0;
    map_one(&st, 0, 0, &l2_on, &r2_on, &lo, &hi, &x, &y, &l, &r);
    check(lo == 0x02 && hi == 0x00, "PS5 Princess Crown: Cross maps to Saturn C");

    memset(&st, 0, sizeof st);
    st.btn_b = 1; /* Circle -> Saturn B (Guard / Evade / Cancel) */
    lo = hi = 0; l2_on = r2_on = 0;
    map_one(&st, 0, 0, &l2_on, &r2_on, &lo, &hi, &x, &y, &l, &r);
    check(lo == 0x01 && hi == 0x00, "PS5 Princess Crown: Circle maps to Saturn B");

    memset(&st, 0, sizeof st);
    st.btn_x = 1; /* Square -> Saturn A (Item Wheel) */
    lo = hi = 0; l2_on = r2_on = 0;
    map_one(&st, 0, 0, &l2_on, &r2_on, &lo, &hi, &x, &y, &l, &r);
    check(lo == 0x04 && hi == 0x00, "PS5 Princess Crown: Square maps to Saturn A");

    memset(&st, 0, sizeof st);
    st.btn_y = 1; /* Triangle -> Saturn Y */
    st.btn_start = 1; /* Options -> Saturn Start */
    lo = hi = 0; l2_on = r2_on = 0;
    map_one(&st, 0, 0, &l2_on, &r2_on, &lo, &hi, &x, &y, &l, &r);
    check(lo == 0x08 && hi == 0x20, "PS5 Princess Crown: Triangle->Y and Options->Start");

    memset(&st, 0, sizeof st);
    st.btn_l1 = 1; st.btn_r1 = 1; /* L1+R1 -> Saturn L+R (Magic Transform / Map) */
    lo = hi = 0; l2_on = r2_on = 0;
    map_one(&st, 0, 0, &l2_on, &r2_on, &lo, &hi, &x, &y, &l, &r);
    check(lo == 0x00 && hi == 0x88, "PS5 Princess Crown: L1/R1 map to Saturn L/R");

    /* Responsive L2/R2 digital thresholds (on >= 64, off <= 32) -> Saturn X/Z */
    memset(&st, 0, sizeof st);
    st.axis_l2 = 10000; /* ~78/255 -> X on */
    st.axis_r2 = 10000; /* ~78/255 -> Z on */
    lo = hi = 0; l2_on = r2_on = 0;
    map_one(&st, 0, 0, &l2_on, &r2_on, &lo, &hi, &x, &y, &l, &r);
    check(hi == 0x50 && l2_on && r2_on, "PS5 Princess Crown: L2/R2 activate Saturn X/Z at ~30% pull");

    st.axis_l2 = 6000; /* ~47/255 -> stays latched above 32 */
    st.axis_r2 = 3000; /* ~23/255 -> releases at/below 32 */
    lo = hi = 0;
    map_one(&st, 0, 0, &l2_on, &r2_on, &lo, &hi, &x, &y, &l, &r);
    check(hi == 0x40 && l2_on && !r2_on, "Digital trigger hysteresis retains L2 above 32 and releases R2 below 32");

    /* D-Pad + Left Stick directions & deadzone */
    memset(&st, 0, sizeof st);
    st.axis_lx = 7000; st.axis_ly = -7000; /* inside deadzone (8000) */
    lo = hi = 0; l2_on = r2_on = 0;
    map_one(&st, 0, 0, &l2_on, &r2_on, &lo, &hi, &x, &y, &l, &r);
    check(lo == 0x00, "Left stick inside deadzone produces no D-Pad input");

    st.axis_lx = -20000; st.axis_ly = 20000; /* Left + Down */
    lo = hi = 0;
    map_one(&st, 0, 0, &l2_on, &r2_on, &lo, &hi, &x, &y, &l, &r);
    check(lo == (0x40 | 0x20), "Left stick maps to Saturn D-Pad in standard pad mode");

    /* 2. Layout 1: PS5 / Vanillaware (Square=Attack/C, Cross=Item/A, Circle=Guard/B) */
    memset(&st, 0, sizeof st);
    st.btn_x = 1; lo = hi = 0; l2_on = r2_on = 0;
    map_one(&st, 1, 0, &l2_on, &r2_on, &lo, &hi, &x, &y, &l, &r);
    check(lo == 0x02, "PS5 Vanillaware: Square maps to Saturn C (Attack/Confirm)");

    memset(&st, 0, sizeof st);
    st.btn_a = 1; lo = hi = 0; l2_on = r2_on = 0;
    map_one(&st, 1, 0, &l2_on, &r2_on, &lo, &hi, &x, &y, &l, &r);
    check(lo == 0x04, "PS5 Vanillaware: Cross maps to Saturn A (Item Wheel)");

    /* 3. Layout 2: Saturn Classic (6-Button) */
    memset(&st, 0, sizeof st);
    st.btn_a = 1; st.btn_b = 1; st.btn_r1 = 1;
    st.btn_x = 1; st.btn_y = 1; st.btn_l1 = 1;
    st.axis_l2 = 20000; st.axis_r2 = 20000;
    lo = hi = 0; l2_on = r2_on = 0;
    map_one(&st, 2, 0, &l2_on, &r2_on, &lo, &hi, &x, &y, &l, &r);
    check(lo == (0x04 | 0x01 | 0x02) && hi == (0x40 | 0x20 | 0x10 | 0x08 | 0x80),
          "Saturn Classic: preserves Cross=A, Circle=B, R1=C, Sq=X, Tri=Y, L1=Z, L2/R2=L/R");

    /* 4. Create/Share chord modifier suppresses gamepad Saturn inputs without clearing keyboard bits */
    memset(&st, 0, sizeof st);
    st.btn_back = 1; st.btn_r1 = 1; st.btn_a = 1; st.dpad_right = 1;
    lo = 0x04; hi = 0x08; /* pre-existing keyboard bits */
    l2_on = r2_on = 0;
    map_one(&st, 0, 0, &l2_on, &r2_on, &lo, &hi, &x, &y, &l, &r);
    check(lo == 0x04 && hi == 0x08, "Create/Share chord suppresses gamepad Saturn buttons while keeping keyboard bits");

    /* 5. 3D Control Pad analog mode keeps authentic 145/85 hysteresis and separates stick from D-Pad */
    memset(&st, 0, sizeof st);
    st.axis_lx = 32767; st.axis_ly = -32768;
    st.axis_l2 = 16000; /* ~125/255: below 145 threshold */
    st.axis_r2 = 22000; /* ~171/255: above 145 threshold -> Saturn R */
    lo = hi = 0; l2_on = r2_on = 0;
    map_one(&st, 0, 1, &l2_on, &r2_on, &lo, &hi, &x, &y, &l, &r);
    check(lo == 0x00 && hi == 0x80 && x == 255 && y == 0 && !l2_on && r2_on,
          "3D pad analog mode keeps stick separate from D-Pad and uses 145/85 L/R trigger hysteresis");

    /* 6. Controller selection prefers PS5 DualSense over generic and virtual controllers */
    check(pad_type_priority(SDL_CONTROLLER_TYPE_PS5) > pad_type_priority(SDL_CONTROLLER_TYPE_PS4) &&
          pad_type_priority(SDL_CONTROLLER_TYPE_PS4) > pad_type_priority(SDL_CONTROLLER_TYPE_XBOXONE) &&
          pad_type_priority(SDL_CONTROLLER_TYPE_XBOXONE) > pad_type_priority(SDL_CONTROLLER_TYPE_VIRTUAL),
          "PS5 DualSense gets highest auto-selection priority");

    printf("controller map: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
