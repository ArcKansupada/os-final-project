#pragma once

#include <cstdint>

namespace devices {

void init();

void random_bytes(void *buf, uint64_t len);

}