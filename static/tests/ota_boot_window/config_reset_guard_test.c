#include "services/config_reset_service.h"
#include "services/config_import_service.h"
#include "services/config_service.h"
#include "services/config_store_service.h"
#include "services/ota_boot_window.h"

#include <assert.h>

static bool pending = true;
static unsigned calls;

bool ota_boot_window_is_unconfirmed(void) { return pending; }
bool config_service_reset_to_defaults(void) { assert(calls++ == 0u); return true; }
bool config_store_reset(void) { assert(calls++ == 1u); return true; }
bool config_service_apply(void) { assert(calls++ == 2u); return true; }
config_import_service_result_t config_import_service_abort(void)
{
    assert(calls++ == 3u);
    return CONFIG_IMPORT_RESULT_NOT_ACTIVE;
}

int main(void)
{
    assert(!config_reset_service_execute(CONFIG_RESET_SCOPE_ALL_KEEP_IDENTITY));
    assert(calls == 0u);
    pending = false;
    assert(config_reset_service_execute(CONFIG_RESET_SCOPE_ALL_KEEP_IDENTITY));
    assert(calls == 4u);
    return 0;
}
