# Source snapshot

The folder layout mirrors the repository. The research CMake target reuses
the repository's board, Pico SDK, FreeRTOS, lwIP/W5500, PSRAM, open62541 and
mbedTLS sources. Those dependencies are deliberately not duplicated here.
Use the original repository checkout recorded in manifest.json, initialize
its pinned submodules, and place this source snapshot over matching paths.
Follow research/minimal_opcua/README.md for the exact Debug build commands.
The versioned baseline is recorded separately from the dirty research sources.

The client and its direct Python helper modules are in static/tools/.
Python 3.12 and asyncua 2.0.1 were used for measurements. Matplotlib is needed
only for graphs. No credentials are required by the minimal None endpoint.

The strict full-matrix analyzer intentionally rejects incomplete matrices.
The delivered report is an explicitly partial analysis of the retained 47
measured runs, each checked against operations.csv. It does not claim a
completed full-matrix analysis. The report-generation scripts are retained
in the original workspace under build/; they do not change firmware.
