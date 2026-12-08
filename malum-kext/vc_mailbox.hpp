#pragma once
/* Clean-room BCM2712 VideoCore Property Mailbox driver (clocks, thermal, board info). */

#include <stdint.h>

namespace ravyn::mbox {

/* Clock IDs defined by Raspberry Pi firmware Property Mailbox protocol */
inline constexpr uint32_t kClkArm   = 3u;
inline constexpr uint32_t kClkCore  = 4u;
inline constexpr uint32_t kClkV3d   = 5u;
inline constexpr uint32_t kClkEmmc2 = 12u;

struct Telemetry {
    uint32_t board_rev;
    uint32_t arm_cur_hz;
    uint32_t arm_meas_hz;
    uint32_t arm_max_hz;
    uint32_t v3d_cur_hz;
    uint32_t v3d_meas_hz;
    uint32_t v3d_max_hz;
    uint32_t temp_millic;
    uint32_t throttled;
};

struct FramebufferInfo {
    uint64_t phys_addr;
    uint32_t size;
    uint32_t width;
    uint32_t height;
    uint32_t virtual_height;
    uint32_t pitch;
    uint32_t depth;
};

struct EdidMode {
    bool valid;
    char manufacturer[4];
    char monitor_name[14];
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz; /* Refresh rate in millihertz, e.g. 60000 */
    uint32_t width_cm;
    uint32_t height_cm;
    bool interlaced;
};

bool init() noexcept;
bool is_ready() noexcept;
bool alloc_framebuffer(uint32_t width, uint32_t height, uint32_t depth, FramebufferInfo &out,
                       bool double_buffer = true) noexcept;
bool set_virtual_offset(uint32_t x, uint32_t y) noexcept;
bool wait_vsync() noexcept;
bool blank_screen(bool blank) noexcept;
uint32_t get_num_displays() noexcept;
bool set_display_num(uint32_t display_id) noexcept;
bool get_edid_block(uint32_t block_num, uint8_t out_block[128]) noexcept;
bool parse_edid_preferred_mode(const uint8_t edid[128], EdidMode &out) noexcept;

bool set_clock_state(uint32_t clk_id, uint32_t state) noexcept;
bool set_clock_rate(uint32_t clk_id, uint32_t rate_hz, uint32_t skip_turbo,
                    uint32_t *actual_hz = nullptr) noexcept;
bool get_clock_rate(uint32_t clk_id, uint32_t *out_hz) noexcept;
bool get_clock_measured(uint32_t clk_id, uint32_t *out_hz) noexcept;
bool get_temperature(uint32_t *out_millic) noexcept;

uint32_t v3d_target_hz() noexcept;
void query_telemetry(Telemetry &out) noexcept;
void set_target_clocks(uint32_t arm_mhz, uint32_t v3d_mhz,
                       uint32_t *actual_arm_mhz, uint32_t *actual_v3d_mhz) noexcept;

}  // namespace ravyn::mbox
