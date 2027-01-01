#include "drivers/modbus_tcp.h"
#include "drivers/modbus_rtu.h"

#include <assert.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static const modbus_tcp_request_t holding = {42, 100, 2, 255, 3};
static const uint8_t good[] = {0,42,0,0,0,7,255,3,4,0x3f,0x80,0,0};
static const uint8_t exception[] = {0,42,0,0,0,3,255,0x83,2};
static const modbus_register_point_t f32 = {100, MODBUS_F32, 2, 0, 0, 1, 0};

static void unavailable(const modbus_tcp_t *c)
{
    double value = 99;
    assert(modbus_tcp_decode(c, &f32, &value) == MODBUS_REGISTER_INVALID);
    assert(value == 99);
}

static void split_reply(const uint8_t *frame, size_t n, modbus_tcp_result_t expected)
{
    for (size_t split = 0; split < n; ++split)
    {
        modbus_tcp_t c = {0};
        assert(modbus_tcp_begin(&c, &holding) == MODBUS_TCP_PENDING);
        if (split)
        {
            assert(modbus_tcp_feed(&c, frame, split) == MODBUS_TCP_PENDING);
            assert(modbus_tcp_begin(&c, &holding) == MODBUS_TCP_BUSY);
            unavailable(&c);
        }
        assert(modbus_tcp_feed(&c, frame + split, n - split) == expected);
        if (expected == MODBUS_TCP_OK)
        {
            double value = 0;
            assert(modbus_tcp_decode(&c, &f32, &value) == MODBUS_REGISTER_OK);
            assert(value == 1);
        }
        else
        {
            assert(c.exception_code == 2);
            unavailable(&c);
        }
        assert(modbus_tcp_begin(&c, &holding) == MODBUS_TCP_PENDING);
        assert(c.exception_code == 0);
        unavailable(&c);
        if (split)
            assert(modbus_tcp_feed(&c, frame, split) == MODBUS_TCP_PENDING);
        assert(modbus_tcp_feed(&c, NULL, 0) == MODBUS_TCP_FRAME_ERROR);
        unavailable(&c);
    }
}

static void requests(void)
{
    const uint8_t tx[] = {0,42,0,0,0,6,255,3,0,100,0,2};
    const uint8_t tx4[] = {0,43,0,0,0,6,7,4,0,0,0,1};
    const uint8_t reply4[] = {0,43,0,0,0,5,7,4,2,255,254};
    modbus_tcp_t c = {0};
    const modbus_tcp_request_t input = {43,0,1,7,4};
    assert(modbus_tcp_begin(&c, &holding) == MODBUS_TCP_PENDING);
    assert(!memcmp(c.tx, tx, sizeof(tx)));
    assert(modbus_tcp_begin(&c, &input) == MODBUS_TCP_BUSY);
    assert(modbus_tcp_feed(&c, good, sizeof(good)) == MODBUS_TCP_OK);
    assert(modbus_tcp_begin(&c, &input) == MODBUS_TCP_PENDING);
    assert(!memcmp(c.tx, tx4, sizeof(tx4)));
    assert(modbus_tcp_feed(&c, reply4, sizeof(reply4)) == MODBUS_TCP_OK);
    const modbus_register_point_t p = {0, MODBUS_I16, 1, 0, 0, 2, 1};
    double v = 0;
    assert(modbus_tcp_decode(&c, &p, &v) == MODBUS_REGISTER_OK);
    assert(v == -3);
}

static void invalid_requests(void)
{
    modbus_tcp_t c = {0};
    const modbus_tcp_request_t invalid[] = {
        {1,0,1,0,3}, {1,0,1,248,3}, {1,0,1,254,3}, {1,0,1,1,6},
        {1,0,0,1,3}, {1,0,17,1,3}, {1,65535,2,1,4}, {1,2,65535,1,4}
    };
    assert(modbus_tcp_begin(NULL, &holding) == MODBUS_TCP_INVALID);
    assert(modbus_tcp_begin(&c, NULL) == MODBUS_TCP_INVALID);
    assert(modbus_tcp_feed(NULL, good, 1) == MODBUS_TCP_INVALID);
    unavailable(NULL);
    for (size_t i = 0; i < sizeof(invalid)/sizeof(*invalid); ++i)
        assert(modbus_tcp_begin(&c, &invalid[i]) == MODBUS_TCP_INVALID);
    assert(c.result == MODBUS_TCP_IDLE);
    assert(modbus_tcp_feed(&c, good, sizeof(good)) == MODBUS_TCP_FRAME_ERROR);
    assert(modbus_tcp_begin(&c, &holding) == MODBUS_TCP_FRAME_ERROR);
}

static void malformed(void)
{
    const uint8_t changes[][2] = {
        {0,1}, {1,41}, {2,1}, {3,1}, {4,255}, {5,0}, {5,2}, {5,3},
        {5,6}, {5,8}, {6,0}, {6,1}, {7,4}, {7,0x83}, {8,3}, {8,6}
    };
    for (size_t i = 0; i < sizeof(changes)/sizeof(*changes); ++i)
    {
        uint8_t bad[sizeof(good)];
        memcpy(bad, good, sizeof(bad));
        bad[changes[i][0]] = changes[i][1];
        modbus_tcp_t c = {0};
        assert(modbus_tcp_begin(&c, &holding) == MODBUS_TCP_PENDING);
        assert(modbus_tcp_feed(&c, bad, sizeof(bad)) == MODBUS_TCP_FRAME_ERROR);
        unavailable(&c);
    }
    for (unsigned i = 0; i < 3; ++i)
    {
        uint8_t bad[sizeof(exception)];
        memcpy(bad, exception, sizeof(bad));
        if (i == 2)
            bad[8] = 0;
        else
            bad[7] = i ? 3 : 0x84;
        modbus_tcp_t c = {0};
        assert(modbus_tcp_begin(&c, &holding) == MODBUS_TCP_PENDING);
        assert(modbus_tcp_feed(&c, bad, sizeof(bad)) == MODBUS_TCP_FRAME_ERROR);
        unavailable(&c);
    }
}

static void header_lengths(void)
{
    uint8_t header[] = {0,42,0,0,0,0,255};
    for (uint32_t length = 0; length <= UINT16_MAX; ++length)
    {
        modbus_tcp_t c = {0};
        assert(modbus_tcp_begin(&c, &holding) == MODBUS_TCP_PENDING);
        header[4] = (uint8_t)(length >> 8);
        header[5] = (uint8_t)length;
        const modbus_tcp_result_t status = modbus_tcp_feed(&c, header, sizeof(header));
        if (length == 3 || length == 7)
            assert(status == MODBUS_TCP_PENDING);
        else
            assert(status == MODBUS_TCP_FRAME_ERROR);
        unavailable(&c);
    }
}

static void stream_errors(void)
{
    uint8_t pair[2 * sizeof(good)];
    memcpy(pair, good, sizeof(good));
    memcpy(pair + sizeof(good), good, sizeof(good));
    const size_t sizes[] = {sizeof(good) + 1, sizeof(pair), SIZE_MAX};
    for (size_t i = 0; i < sizeof(sizes)/sizeof(*sizes); ++i)
    {
        modbus_tcp_t c = {0};
        assert(modbus_tcp_begin(&c, &holding) == MODBUS_TCP_PENDING);
        assert(modbus_tcp_feed(&c, pair, sizes[i]) == MODBUS_TCP_FRAME_ERROR);
        unavailable(&c);
    }
    modbus_tcp_t c = {0};
    assert(modbus_tcp_begin(&c, &holding) == MODBUS_TCP_PENDING);
    assert(modbus_tcp_feed(&c, good, sizeof(good)) == MODBUS_TCP_OK);
    assert(modbus_tcp_feed(&c, good, 1) == MODBUS_TCP_FRAME_ERROR);
    unavailable(&c);
    c = (modbus_tcp_t){0};
    assert(modbus_tcp_begin(&c, &holding) == MODBUS_TCP_PENDING);
    const uint8_t huge[] = {0,42,0,0,255,255,255};
    assert(modbus_tcp_feed(&c, huge, sizeof(huge)) == MODBUS_TCP_FRAME_ERROR);
}

static void maximum_read(void)
{
    modbus_tcp_t c = {0};
    const modbus_tcp_request_t r = {65535,65520,16,247,4};
    uint8_t frame[41] = {255,255,0,0,0,35,247,4,32};
    frame[39] = 0x12;
    frame[40] = 0x34;
    assert(modbus_tcp_begin(&c, &r) == MODBUS_TCP_PENDING);
    assert(c.tx[8] == 255 && c.tx[9] == 240 && c.tx[11] == 16);
    for (size_t i = 0; i < sizeof(frame); ++i)
        assert(modbus_tcp_feed(&c, frame+i, 1) == (i == 40 ? MODBUS_TCP_OK : MODBUS_TCP_PENDING));
    double v = 0;
    modbus_register_point_t p = {65535, MODBUS_U16, 1, 0, 0, 1, 0};
    assert(modbus_tcp_decode(&c, &p, &v) == MODBUS_REGISTER_OK);
    assert(v == 0x1234);
    p.type = MODBUS_U32;
    p.width = 2;
    assert(modbus_tcp_decode(&c, &p, &v) == MODBUS_REGISTER_INVALID);
    assert(v == 0x1234);
}

/* RTU framing is covered by modbus_rtu_test.c. Supply its already
 * validated payload here to compare both public decode paths directly. */
static void compare_point(const uint8_t bytes[4], modbus_register_point_t p,
                          modbus_register_result_t expected, double result)
{
    modbus_rtu_t rtu = {.request = {1,3,100,2}, .result = RTU_OK, .used = 9};
    memcpy(rtu.frame + 3, bytes, 4);
    modbus_tcp_t tcp = {0};
    assert(modbus_tcp_begin(&tcp, &holding) == MODBUS_TCP_PENDING);
    assert(modbus_tcp_feed(&tcp, good, 9) == MODBUS_TCP_PENDING);
    assert(modbus_tcp_feed(&tcp, bytes, 4) == MODBUS_TCP_OK);
    double a = 123, b = 123;
    modbus_rtu_result_t status = expected == MODBUS_REGISTER_OK ? RTU_OK :
        expected == MODBUS_REGISTER_NONFINITE ? RTU_NONFINITE : RTU_INVALID;
    assert(modbus_rtu_decode(&rtu, &p, &a) == status);
    assert(modbus_tcp_decode(&tcp, &p, &b) == expected);
    assert(a == result && b == result);
    /* A point error must not poison its sibling in the same response. */
    const modbus_register_point_t sibling = {101, MODBUS_U16, 1, 0, 0, 1, 0};
    assert(modbus_tcp_decode(&tcp, &sibling, &b) == MODBUS_REGISTER_OK);
    assert(b == 256 * bytes[2] + bytes[3]);
}

static void mappings(void)
{
    const uint8_t floats[][4] = {
        {0x3f,0x80,0,0}, {0x80,0x3f,0,0}, {0,0,0x3f,0x80}, {0,0,0x80,0x3f}
    };
    const uint8_t words[][4] = {
        {0x80,1,2,3}, {1,0x80,3,2}, {2,3,0x80,1}, {3,2,1,0x80}
    };
    for (unsigned i = 0; i < 4; ++i)
    {
        modbus_register_point_t p = {100, MODBUS_F32, 2, i & 1, i >> 1, 2, -1};
        compare_point(floats[i], p, MODBUS_REGISTER_OK, 1);
        p.scale = 1;
        p.offset = 0;
        p.type = MODBUS_U32;
        compare_point(words[i], p, MODBUS_REGISTER_OK, 0x80010203u);
        p.type = MODBUS_I32;
        compare_point(words[i], p, MODBUS_REGISTER_OK, 0x80010203u - 4294967296.0);
        p.address += p.word_order;
        p.width = 1;
        p.word_order = 0;
        p.type = MODBUS_U16;
        compare_point(words[i], p, MODBUS_REGISTER_OK, 32769);
        p.type = MODBUS_I16;
        compare_point(words[i], p, MODBUS_REGISTER_OK, -32767);
    }
    const uint8_t nan_bytes[] = {0x7f,0xc0,0,0}, inf_bytes[] = {0x7f,0x80,0,0};
    compare_point(nan_bytes, f32, MODBUS_REGISTER_NONFINITE, 123);
    compare_point(inf_bytes, f32, MODBUS_REGISTER_NONFINITE, 123);
    modbus_register_point_t p = {100, MODBUS_U16, 1, 0, 0, DBL_MAX, 0};
    compare_point(words[0], p, MODBUS_REGISTER_NONFINITE, 123);
    const modbus_register_point_t bad[] = {
        {99,0,1,0,0,1,0}, {101,2,2,0,0,1,0}, {100,5,2,0,0,1,0},
        {100,0,2,0,0,1,0}, {100,4,1,0,0,1,0}, {100,0,1,0,1,1,0},
        {100,2,2,2,0,1,0}, {100,4,2,0,2,1,0}, {100,2,2,0,0,0,0},
        {100,2,2,0,0,NAN,0}, {100,2,2,0,0,1,INFINITY}
    };
    for (size_t i = 0; i < sizeof(bad)/sizeof(*bad); ++i)
        compare_point(words[0], bad[i], MODBUS_REGISTER_INVALID, 123);
}

static void register_limits(void)
{
    assert(modbus_period_valid(2000) && modbus_period_valid(60000));
    assert(!modbus_period_valid(1990) && !modbus_period_valid(60010));
    assert(!modbus_period_valid(2001));
    double v = 7;
    const uint8_t data[4] = {0};
    assert(modbus_register_decode(data, SIZE_MAX, 100, &f32, &v) == MODBUS_REGISTER_INVALID);
    assert(modbus_register_decode(data, SIZE_MAX - 1, 100, &f32, &v) == MODBUS_REGISTER_INVALID);
    assert(modbus_register_decode(data, 3, 100, &f32, &v) == MODBUS_REGISTER_INVALID);
    assert(modbus_register_decode(data, 4, 65535, &f32, &v) == MODBUS_REGISTER_INVALID);
    assert(modbus_register_decode(NULL, 4, 100, &f32, &v) == MODBUS_REGISTER_INVALID);
    assert(modbus_register_decode(data, 4, 100, NULL, &v) == MODBUS_REGISTER_INVALID);
    assert(modbus_register_decode(data, 4, 100, &f32, NULL) == MODBUS_REGISTER_INVALID);
    assert(v == 7);
}

int main(void)
{
    requests();
    invalid_requests();
    split_reply(good, sizeof(good), MODBUS_TCP_OK);
    split_reply(exception, sizeof(exception), MODBUS_TCP_EXCEPTION);
    malformed();
    header_lengths();
    stream_errors();
    maximum_read();
    mappings();
    register_limits();
    printf("Modbus TCP framing and shared RTU mapping: PASS (%zu bytes on host)\n", sizeof(modbus_tcp_t));
    return 0;
}
