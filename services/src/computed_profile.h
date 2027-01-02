#ifndef SERVICES_COMPUTED_PROFILE_H
#define SERVICES_COMPUTED_PROFILE_H
#include "computed_graph.h"
#define COMPUTED_WIRE_BYTES 6472u

bool config_service_apply_computed(const device_profile_config_t *profile, const computed_table_t *table,
                                    uint32_t sequence, bool (*advance)(uint32_t));
bool computed_profile_uses(const device_profile_config_t *profile, unsigned driver);
bool computed_profile_encode(const device_profile_config_t *profile, const computed_table_t *table,
                             uint8_t *wire, size_t size);
bool computed_profile_decode(const uint8_t *wire, size_t size, device_profile_config_t *profile,
                             computed_table_t *table);
bool computed_profile_export(const device_profile_config_t *profile, const computed_table_t *table,
                             char *buffer, size_t capacity);
bool computed_profile_fits(const device_profile_config_t *profile, const computed_table_t *table);
const computed_table_t *config_service_definitions(const device_profile_config_t *profile);
config_validate_service_result_t computed_profile_parse(const uint8_t *data, size_t size,
    device_profile_config_t *profile, computed_table_t *table, char *message, size_t capacity);
#endif
