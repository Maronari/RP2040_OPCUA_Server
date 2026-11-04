# Comparison boundary

The external reference is H. Raddatz et al., *Comparative Evaluation of
open62541 OPC UA Servers on Embedded Devices*, IEEE INDIN 2025, pp. 1–6,
[DOI 10.1109/INDIN64977.2025.11279152](https://doi.org/10.1109/INDIN64977.2025.11279152).
Bibliographic details are confirmed by the authors' [University of Rostock
publication list](https://www.imd.uni-rostock.de/en/forschung/veroeffentlichungen/publikationen/publikationen-2025/).

The authors' [public experimental summary](https://www.adaept.de/en/blog/performance-of-open62541-opc-ua-servers-on-embedded-hardware)
describes STM32H757 and ESP32-WROVER-E running open62541 with Zephyr. It reports
approximately 1 ms STM32H7 response time at 200 requests/s and approximately
5 ms ESP32 response time at 200 requests/s, including a four-client ESP32 case.
These are published contextual numbers, not measurements made with our client.
The complete paper's detailed configuration and raw samples have not been
obtained here; the summary alone does not establish matched security, client
implementation, Namespace 0, payload, timing population or in-flight limits.

Our independent implementation uses RP2350B, FreeRTOS, lwIP and W5500 over SPI
on the existing Waveshare board. It retains the checked-in open62541 1.5.7 FULL
Namespace 0 amalgamation and PSRAM-backed protocol heaps. Only the measured
UInt32 source cell is explicitly in internal SRAM. The endpoint is Security
None on the isolated test link. No Zephyr, industrial board or alternate
Ethernet hardware is used.

Record actual CPU/SPI frequencies, task scheduling, client/library versions,
firmware binary SHA-256 and network setup beside every RP2350 measurement.
Closed-loop and open-loop are distinct populations; publish offered rate,
successful rate and client-side missed sends separately. An in-flight cap can
limit observed throughput, so the resulting plateau is not automatically the
server's absolute maximum. Do not label missed sends as rejected server Reads.

The same supplied Python client can be run against other devices when they
are available. No STM32H757 or ESP32 hardware was present for a new matched
measurement in this task. Do not plot published reference numbers as new
measurements or infer a processor-only speed ratio: RTOS, host client, Ethernet
controller/interface, stack build, scheduling, security and data model differ.
