/**
 * @file
 * @brief Host-test seam for security_service: binds the transactional
 * security backend to injected storage callbacks instead of the RP2350 Flash
 * binding (mirrors config_store_service_init_with_storage()).
 *
 * Production code never calls this. Firmware builds keep the Flash binding
 * (config_transaction_backend_init_security_flash()).
 */
#ifndef SERVICES_SECURITY_SERVICE_TEST_SEAM_H
#define SERVICES_SECURITY_SERVICE_TEST_SEAM_H

#include "drivers/config_transaction_backend.h"

/**
 * @brief Uses @p storage (copied) for every later security_service_init();
 * NULL restores the Flash binding. Takes effect at the next init.
 */
void security_service_set_backend_storage(const config_transaction_storage_t *storage);

#endif
