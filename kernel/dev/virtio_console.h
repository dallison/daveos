#pragma once

#include "kresult.h"
#include "poll_wait.h"

#include <cstddef>
#include <cstdint>

/*
 * virtio-mmio console (modern / version 2). Port 0 receiveq/transmitq plus
 * VIRTIO_CONSOLE_F_SIZE for host winsize / config-change SIGWINCH.
 *
 * When probe() succeeds, ConsoleDevice I/O and smoke queue_input prefer this
 * backend over the PL011 UART.
 */
namespace VirtioConsole {

[[nodiscard]] bool probe();
[[nodiscard]] bool ready();

void winsize(uint16_t* rows, uint16_t* cols);
void set_winsize(uint16_t rows, uint16_t cols);

[[nodiscard]] KResult<int64_t> read(uintptr_t user_buf, size_t len);
[[nodiscard]] KResult<int64_t> write(uintptr_t user_buf, size_t len);
void write_kernel(const char* data, size_t len);

void queue_input(const char* data, size_t len);
void drain_rx();
void recheck_reader();
void on_vtime();

[[nodiscard]] uint16_t poll(uint16_t events);
void poll_subscribe(PollWaiter* w) pre(w != nullptr);
void poll_unsubscribe(PollWaiter* w) pre(w != nullptr);

}  // namespace VirtioConsole
