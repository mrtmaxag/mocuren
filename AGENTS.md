## Development board ESP32-S3N16R8 dev kit

- Library stack is ESP-idf lib for ESP32 

## Resource Rules
- Static allocation only after init; no `malloc` in long-running paths.
- Local stack > 256 bytes requires justification.
- Large (more than 8 bytes) constant tables → `static const` (Flash, not RAM).
- Hot paths: no `std::string`, no blocking, no logging.
- Using size defined variables uint8_t, uint16_t and so on in places with cross platform talk and protocol size dependency matters

## Concurrency
- ISR-shared variables must be `volatile`.
- Never call blocking RTOS APIs from an ISR; use ISR-safe APIs.
- Defer heavy work to tasks/work queues.

