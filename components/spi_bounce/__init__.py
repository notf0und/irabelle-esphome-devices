"""Display transfers from PSRAM go through one permanently reserved internal buffer.

ESP-IDF's own options both fail on this board while a reply is playing:
  default          allocates a 4 KB internal copy per transfer -> "err 101" (no memory)
  psram_dma: true  reads PSRAM directly, which is too slow at times -> "err 103" (underflow)
Either way that part of the screen is not drawn.
"""

import esphome.codegen as cg
import esphome.config_validation as cv

CODEOWNERS = []
DEPENDENCIES = ["esp32", "spi"]
CONFIG_SCHEMA = cv.Schema({})


async def to_code(config):
    cg.add_build_flag("-Wl,--wrap=spi_device_polling_start")
