// See __init__.py. The linker sends every spi_device_polling_start() call here.
#include <cstring>
#include <driver/spi_master.h>
#include <esp_attr.h>
#include <esp_memory_utils.h>

static constexpr size_t BOUNCE_SIZE = 4096;  // ESPHome sends at most 4092 bytes at a time
DMA_ATTR static uint8_t bounce[BOUNCE_SIZE];

extern "C" esp_err_t __real_spi_device_polling_start(spi_device_handle_t handle, spi_transaction_t *t,
                                                     TickType_t ticks);

extern "C" esp_err_t __wrap_spi_device_polling_start(spi_device_handle_t handle, spi_transaction_t *t,
                                                     TickType_t ticks) {
  // Quad writes only: that is the display, used from the main loop alone and finished
  // (polling_end) before the next one starts, so one buffer is enough.
  const size_t bytes = (t->length + 7) / 8;
  if ((t->flags & SPI_TRANS_MODE_QIO) && !(t->flags & SPI_TRANS_USE_TXDATA) && t->rxlength == 0 && bytes > 0 &&
      bytes <= BOUNCE_SIZE && esp_ptr_external_ram(t->tx_buffer)) {
    memcpy(bounce, t->tx_buffer, bytes);
    t->tx_buffer = bounce;  // ESPHome sets tx_buffer again for every chunk
  }
  return __real_spi_device_polling_start(handle, t, ticks);
}
