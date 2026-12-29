# RK3588 video decoder: power, clocks, reset and memory unit

[`rk3588_vdec_power.hpp`](../../../drivers/experimental/rk3588/rk3588_vdec_power.hpp) and [`rk3588_iommu.hpp`](../../../drivers/experimental/rk3588/rk3588_iommu.hpp) replace code that
was looked up in GPL drivers and never was in a pull request here. They were written again from Rockchip's manual by a writer who had not seen that code.

**The runs on the board below are from [this port's fork](https://github.com/MordorMinion/ProjectMalum/tree/rk3588), where the same two files are in use.** In this repository no driver calls them yet.

| Date | Who | What |
|---|---|---|
| 29 December 2026 | Claude (Anthropic), describer | [TASK.md](TASK.md) and [RULES.md](RULES.md) |
| 29 December 2026 | Claude (Anthropic, Claude Opus 5.6), writer: a new session that the owner started, with this task, the rules and 90 pages of the manual | `rk3588_iommu.hpp`, `rk3588_vdec_power.hpp`, `rk3588_vdec_test.cpp`, [PROVENANCE.md](PROVENANCE.md), [QUESTIONS.md](QUESTIONS.md). The owner keeps the session's log |
| 29 December 2026 | Describer | Put behind the drivers, tried on the board, compared with Linux. The two headers and the test are as delivered, but for their formatting (clang-format). The writer got no answers back: nothing had to be changed |

## Tried on the Orange Pi 5 Plus

- H.264, HEVC and VP9 with 10 bits, HEVC with 3840x2160: each picture is the same as with the old version, and those were compared with ffmpeg's. The speed is the same
- Four films at once, one of them AV1 by the other decoder: 20 of 20 right
- Twelve runs of damaged films (40 and 2000 wrong bits), with `restart()` at least 40 times; the films after them are right
- A trial kernel stopped the core's clock in the middle of a job, twice in a row as well: `restart()` brought it back each time. Then three calls of `restart()` failed on purpose: the driver tried again, and the next film was right
- The display and the 2D engine use the new memory unit's code
- Ten minutes of HEVC with 3840x2160 and 10 bits, three films at once: 753 runs, about 45,000 pictures, none wrong
- Not tried: a unit that stands in a page fault, a domain whose memory repair does not end, a bus unit that does not come to rest

## Compared with other code

By a script that looks for the same run of symbols, for the same run after all names and numbers are made equal, for the same words in comments, and for shared names; and by reading. Against Linux v6.14 (`rockchip-iommu.c`,
`pm-domains.c`, `clk-rk3588.c`, `rst-rk3588.c`), Rockchip's kernel 6.1 (`rockchip-iommu.c`, `mpp_rkvdec2.c`, `mpp_iommu.c`) and this port's old version.

- Linux's and Rockchip's: at most 7 symbols in a row, 17 with names made equal, no comment. Between two versions of Linux's own driver the script finds 489, and 130 in a renamed piece of it. The shared names are the manual's words (`paging`,
  `page_fault`, `bus_error`, `rkvdec0`)
- The old version: at most 14 symbols, from the interface in this task. One helper has the same name in both, `becomes`; it is not in Linux. The same kind of model wrote both
- The order of steps in `start()` is another one than in both: a unit in use is stalled and not reset

## Answers to QUESTIONS.md

- 2, the table's address read back: `start()` compares bits 31:12 and always succeeds. All 32 bits were not looked at
- 4 and 5: nobody uses the memory unit's own interrupt, and after a page fault the decoder goes through `restart()` and `start()`
- 7: yes, the CCU's clock has run at 750 MHz since 24 December
- 8 and 9: works as chosen
- 18: the driver keeps the memory of all programs until a `restart()` succeeds, starts no job and does not call `on()` meanwhile
- The others are open. None of them has shown on the board
