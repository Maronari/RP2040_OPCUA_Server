#include "modbus_tcp_transport.h"
#include <stdlib.h>

/* Validation and serialization must never open or poll a connection. */
bool mb_transport_post(mb_transport_t *t, const mb_grant_t *grant)
{
    (void)t;
    (void)grant;
    abort();
}

bool mb_transport_take(mb_transport_t *t, uint32_t bank, mb_completion_t *out)
{
    (void)t;
    (void)bank;
    (void)out;
    abort();
}
