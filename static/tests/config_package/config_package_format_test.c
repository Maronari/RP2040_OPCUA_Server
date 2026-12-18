/* Host harness: parse one RP2CFG01 file and print the result and fields. */
#include <stdio.h>
#include <stdlib.h>

#include "services/config_package_format.h"

int main(int argc, char **argv)
{
    static uint8_t buffer[64 * 1024];
    config_package_view_t view;
    FILE *file;
    size_t size;
    config_package_parse_result_t result;

    if (argc != 2 || (file = fopen(argv[1], "rb")) == NULL)
    {
        return 2;
    }
    size = fread(buffer, 1u, sizeof(buffer), file);
    fclose(file);
    result = config_package_parse(argc == 2 && size == 0u ? NULL : buffer, size, &view);
    printf("%s", config_package_parse_result_to_string(result));
    if (result == CONFIG_PACKAGE_PARSE_OK)
    {
        printf(" key=%lu size=%lu schema=%lu format=%lu seq=%lu scope=%lu hw=%s fw=%s target=%s"
               " payload_offset=%ld sig_r_offset=%ld",
               (unsigned long)view.key_id, (unsigned long)view.payload_size,
               (unsigned long)view.payload_schema_version, (unsigned long)view.payload_format,
               (unsigned long)view.sequence, (unsigned long)view.target_scope,
               view.hardware_profile_id, view.firmware_profile_id, view.target_device,
               (long)(view.payload - buffer), (long)(view.signature_r - buffer));
    }
    /* A NULL view pointer must not crash and must report TRUNCATED. */
    if (config_package_parse(buffer, size, NULL) != CONFIG_PACKAGE_PARSE_TRUNCATED)
    {
        printf(" NULL-VIEW-NOT-REJECTED");
        return 3;
    }
    printf("\n");
    return 0;
}
