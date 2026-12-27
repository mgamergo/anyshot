// The pictures of the stamp tool, in the order of quick_stamps() in core/settings.blood.
#include <stdint.h>
#include <string.h>

static const uint8_t S_1f446[] = {
#embed "stamps/1f446.png"
};
static const uint8_t S_1f447[] = {
#embed "stamps/1f447.png"
};
static const uint8_t S_1f448[] = {
#embed "stamps/1f448.png"
};
static const uint8_t S_1f449[] = {
#embed "stamps/1f449.png"
};
static const uint8_t S_2705[] = {
#embed "stamps/2705.png"
};
static const uint8_t S_274c[] = {
#embed "stamps/274c.png"
};
static const uint8_t S_26a0[] = {
#embed "stamps/26a0.png"
};
static const uint8_t S_2753[] = {
#embed "stamps/2753.png"
};
static const uint8_t S_1f525[] = {
#embed "stamps/1f525.png"
};
static const uint8_t S_1f41b[] = {
#embed "stamps/1f41b.png"
};
static const uint8_t S_1f440[] = {
#embed "stamps/1f440.png"
};
static const uint8_t S_1f4a1[] = {
#embed "stamps/1f4a1.png"
};
static const uint8_t S_1f3af[] = {
#embed "stamps/1f3af.png"
};
static const uint8_t S_2b50[] = {
#embed "stamps/2b50.png"
};
static const uint8_t S_2764[] = {
#embed "stamps/2764.png"
};
static const uint8_t S_1f44d[] = {
#embed "stamps/1f44d.png"
};
static const uint8_t S_1f44e[] = {
#embed "stamps/1f44e.png"
};

#define STAMP(c) { S_##c, sizeof S_##c }
static const struct { const uint8_t *png; uint64_t len; } STAMPS[] = {
    STAMP(1f446), STAMP(1f447), STAMP(1f448), STAMP(1f449), STAMP(2705), STAMP(274c),
    STAMP(26a0), STAMP(2753), STAMP(1f525), STAMP(1f41b), STAMP(1f440), STAMP(1f4a1),
    STAMP(1f3af), STAMP(2b50), STAMP(2764), STAMP(1f44d), STAMP(1f44e),
};

// Copies one PNG to `out` when it fits and returns its size, or 0 when there is no such stamp.
uint64_t anyshot_text_stamp(uint32_t ix, uint8_t *out, uint64_t cap) {
    if (ix >= sizeof STAMPS / sizeof *STAMPS) return 0;
    if (STAMPS[ix].len <= cap) memcpy(out, STAMPS[ix].png, STAMPS[ix].len);
    return STAMPS[ix].len;
}
