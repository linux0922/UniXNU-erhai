#include "NativeLegacyRequest.h"
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reuse the unchanged original generic framebuffer implementation. Unknown
// backend leaves stop; this class is not yet a published system display.
#include "OriginalLegacyFramebufferABI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMpowerState.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/pexpert.h>
#include <DiagFont.h>
extern "C" __attribute__((noreturn)) void native_legacy_backend_guard(unsigned,void *,void *);
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" bool native_legacy_gop_mapping_observed(IOService *,IOMemoryMap *,uint32_t,uint32_t);
extern "C" void native_legacy_registration_observed(IOService *);
extern "C" void native_legacy_swap_stage(unsigned);
extern "C" void native_legacy_client_enter(task_t,uint32_t);
// Panel brightness service (sheng-backlight=1), defined at the end of this file.
// Upstream names these arguments without a prefix (backlight, backlight-control); this tree still ships the sheng- spellings, so both are
// accepted and the prefixed one wins when present.
static bool backwardLightWanted(void) {
    unsigned value=0;
    if(PE_parse_boot_argn("backlight",&value,sizeof value))return value==1;
    if(PE_parse_boot_argn("sheng-backlight",&value,sizeof value))return value==1;
    return false;
}
extern "C" void erhai_backlight_probe(IOService *);
extern "C" void native_legacy_client_observed(IOReturn,IOUserClient *);
extern "C" void native_legacy_pm_observed(unsigned,IOReturn,unsigned long);
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *),native_legacy_surface_allocation(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" void native_legacy_frame_observed(unsigned kind,uint64_t count,uint64_t minx,uint64_t miny,uint64_t maxx,uint64_t maxy);
extern "C" void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other);
extern "C" void native_legacy_swap_validation_observed(bool,unsigned,const void *,const void *);
// The surface of a rejected swap, as the validator read it: width, height, format, planes, stride, allocation, descriptor length.
extern "C" void native_legacy_surface_rejected(uint64_t,uint64_t,uint32_t,uint32_t,uint64_t,uint64_t,uint64_t);
// What the plane an accepted swap was copied from really holds, for the boot page: [0] per-mille of pixels whose fourth byte is 0xFF (a 32-bit
// BGRA surface keeps alpha opaque everywhere, a packed 10-bit one does not), [1] the first pixel word, [2] width | height<<16, [3] samples taken.
extern "C" {
volatile uint32_t native_legacy_plane_probe[5];
// First mapped b3a8 swap. This records the copy layout, not IOSurface plane metadata.
volatile uint32_t native_legacy_b3a8_ready;
uint32_t native_legacy_b3a8_copy[6];
// Store each format and its result together for the asynchronous display worker.
volatile uint64_t native_legacy_frame_validation;
volatile uint64_t native_legacy_frame_mapping;
volatile uint32_t native_legacy_b3a8_stage;
}
// Property sets the framebuffer service itself received (keys: 1 brightness, 2 FadePeriod, 4 IODisplayParameters).
extern "C" volatile uint32_t native_legacy_display_props_calls=0,native_legacy_display_props_keys=0;
// Which keys user space sets on the framebuffer itself: [0] brightness, [1] backlight-level, [2] other, [3] last value.
extern "C" volatile uint32_t native_legacy_display_props_by_key[4]={0,0,0,0};
extern "C" { volatile uint32_t erhai_display_nits_requests; }
// Filled in by the brightness service at the end of this file.
extern "C" volatile uint32_t erhai_backlight_stats[24];
extern "C" volatile uint32_t erhai_backlight_fade_fallbacks;
extern "C" volatile uint32_t erhai_backlight_policy_accepts;
extern "C" volatile int32_t erhai_button_stats[4] __attribute__((weak_import));
extern "C" uint32_t erhai_wifi_vrm_status(void) __attribute__((weak_import));
extern "C" uint64_t erhai_wifi_vrm_readback(void) __attribute__((weak_import));
extern "C" unsigned erhai_wifi_vrm_millivolts(unsigned) __attribute__((weak_import));
extern "C" uint64_t erhai_wifi_board_status(void) __attribute__((weak_import));
extern "C" uint64_t erhai_wifi_sn4_tcs(void) __attribute__((weak_import));
extern "C" uint32_t erhai_wifi_gpu_checkpoint(void) __attribute__((weak_import));
extern "C" uint32_t erhai_wifi_spmi_status(void) __attribute__((weak_import));
extern "C" uint32_t erhai_wifi_spmi_sample(unsigned) __attribute__((weak_import));
extern "C" uint32_t erhai_wifi_rail_vote(void) __attribute__((weak_import));
extern "C" uint32_t erhai_wifi_cold_status(uint32_t *, uint32_t *) __attribute__((weak_import));
extern "C" uint32_t erhai_wifi_cold_bar(uint32_t *) __attribute__((weak_import));
extern "C" uint32_t erhai_wifi_cold_bar_size(void) __attribute__((weak_import));
extern "C" void erhai_wifi_mhi_frame_retired() __attribute__((weak_import));
extern "C" uint32_t erhai_wifi_mhi_probe(uint32_t *) __attribute__((weak_import));
#include "ErhaiWifi.inc"
static uint32_t backlightTraceCounts[4];
static uint32_t backlightTraceOther[2];
static uint64_t backlightTraceIdentity;

extern "C" void erhai_backlight_trace(unsigned stage, unsigned pid, unsigned keys, const char *name) {
    if (!keys) {
        if (stage < 2) __atomic_fetch_add(&backlightTraceOther[stage], 1, __ATOMIC_RELAXED);
        return;
    }
    if (stage == 0) {
        // Keep the process prefix, PID and original keys together in one atomic snapshot.
        uint64_t identity = ((uint64_t)(pid & 0x7fffff) << 5) | keys;
        for (unsigned i = 0; i < 5 && name[i]; ++i)
            identity |= (uint64_t)((unsigned char)name[i] & 127) << (28 + 7 * i);
        __atomic_store_n(&backlightTraceIdentity, identity, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&backlightTraceCounts[stage], 1, __ATOMIC_RELAXED);
}

static void drawErhaiTrace(IOMemoryMap *mapping, bool wifi) {
    constexpr unsigned scale = 3, left = 16, bottom = 72, rowHeight = 12 * scale, cell = 6 * scale;
    static constexpr uint64_t font[] = GLYPH_FONT;
    PE_Video video{};
    if (!mapping || PE_current_console(&video) || video.v_baseAddr != mapping->getPhysicalAddress() ||
        (video.v_depth & 255) != 32 || video.v_height < bottom + rowHeight ||
        !native_legacy_surface_bounds(video.v_width, video.v_height, video.v_rowBytes,
                                      mapping->getLength(), mapping->getLength())) return;
    volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(mapping->getVirtualAddress());
    if (!base || (video.v_rowBytes & 3)) return;
    const uint64_t top = video.v_height - bottom - rowHeight;

    const uint64_t identity = __atomic_load_n(&backlightTraceIdentity, __ATOMIC_RELAXED);
    char name[6] = {};
    for (unsigned i = 0; i < 5; ++i) name[i] = (char)((identity >> (28 + 7 * i)) & 127);
    char line[160] = {};
    const uint32_t vrm = wifi && erhai_wifi_vrm_status ? erhai_wifi_vrm_status() : 0;
    const uint64_t vrmRead = wifi && erhai_wifi_vrm_readback ? erhai_wifi_vrm_readback() : 0;
    int length = vrmRead ?
        snprintf(line, sizeof line, "WIFI S=%d PD=%x CK=%x RS=%u GPIO=%03x VRM=%03x/%03x RD=%u/%03x/%03x/%03x/%d",
                 wifiSnapshot.stage, wifiSnapshot.power, wifiSnapshot.clocksOff, wifiSnapshot.reset,
                 wifiSnapshot.pins, vrm & 0x1ffu, (vrm >> 16) & 0x1ffu,
                 unsigned(vrmRead >> 40), unsigned(vrmRead & 0x1ffu), unsigned((vrmRead >> 9) & 0x1ffu),
                 unsigned((vrmRead >> 18) & 0x1ffu), int(int8_t(vrmRead >> 27))) :
        wifi ?
        snprintf(line, sizeof line, "WIFI S=%d PD=%x CLKOFF=%x RST=%u GPIO=%03x RC=%08x L=%08x VRM=%u/%03x/%03x",
                 wifiSnapshot.stage, wifiSnapshot.power, wifiSnapshot.clocksOff, wifiSnapshot.reset,
                 wifiSnapshot.pins, wifiSnapshot.rcId, wifiSnapshot.link,
                 vrm >> 31, vrm & 0x1ffu, (vrm >> 16) & 0x1ffu) :
        snprintf(line, sizeof line, "BL IN=%u DEN=%u OUT=%u REG=%u AUTH=%u CUT=%u RQ=%u W=%u P=%u %.5s K=%x OTHER=%u/%u",
             __atomic_load_n(&backlightTraceCounts[0], __ATOMIC_RELAXED),
             __atomic_load_n(&backlightTraceCounts[1], __ATOMIC_RELAXED),
             __atomic_load_n(&backlightTraceCounts[2], __ATOMIC_RELAXED),
             __atomic_load_n(&backlightTraceCounts[3], __ATOMIC_RELAXED),
             __atomic_load_n(&erhai_backlight_policy_accepts, __ATOMIC_RELAXED),
             __atomic_load_n(&erhai_backlight_fade_fallbacks, __ATOMIC_RELAXED),
             __atomic_load_n(&erhai_backlight_stats[1], __ATOMIC_RELAXED),
             __atomic_load_n(&erhai_backlight_stats[2], __ATOMIC_RELAXED),
             (unsigned)((identity >> 5) & 0x7fffff), name, (unsigned)(identity & 31),
             __atomic_load_n(&backlightTraceOther[0], __ATOMIC_RELAXED),
             __atomic_load_n(&backlightTraceOther[1], __ATOMIC_RELAXED));
    const uint32_t gpu = wifi && erhai_wifi_gpu_checkpoint ? erhai_wifi_gpu_checkpoint() : 0;
    if (wifi && length >= 0 && size_t(length) < sizeof line) {
        const int used = gpu ?
            snprintf(line + length, sizeof line - length, " GPU=%u/%u/%u",
                     gpu & 0xff, (gpu >> 8) & 0xff, (gpu >> 16) & 0x7fff) :
            snprintf(line + length, sizeof line - length, " GPU=WAIT");
        if (used >= 0) length += used;
    }
    if (&erhai_button_stats && length >= 0 && (size_t)length < sizeof line) {
        snprintf(line + length, sizeof line - length, " KEY=%d/%x/%d/%d",
                 __atomic_load_n(&erhai_button_stats[0], __ATOMIC_RELAXED),
                 (unsigned)__atomic_load_n(&erhai_button_stats[1], __ATOMIC_RELAXED),
                 __atomic_load_n(&erhai_button_stats[2], __ATOMIC_RELAXED),
                 __atomic_load_n(&erhai_button_stats[3], __ATOMIC_RELAXED));
    }
    const auto drawLine = [&](const char *line, uint64_t top) {
        for (unsigned i = 0; line[i] && left + (i + 1) * cell <= video.v_width; ++i) {
            unsigned char c = (unsigned char)line[i];
            if (c < 32 || c > 126) c = '?';
            const uint64_t bits = font[c - 32];
            for (unsigned gy = 0; gy < 12; ++gy) {
                const uint32_t scan = (uint32_t)(gy < 6 ? bits >> 32 : bits) >> ((gy % 6) * 5);
                for (unsigned dy = 0; dy < scale; ++dy) {
                    auto *row = reinterpret_cast<volatile uint32_t *>(base + (top + gy * scale + dy) * video.v_rowBytes);
                    for (unsigned gx = 0; gx < cell; ++gx)
                        row[left + i * cell + gx] = (scan & (1u << (gx / scale))) && gx / scale < 5 ? 0xffffffff : 0xff000000;
                }
            }
        }
    };
    drawLine(line, top);
    if (wifi && top >= rowHeight && erhai_wifi_mhi_probe) {
        uint32_t regs[6] = {0, 0, 0, 0, 0, UINT32_MAX};
        const uint32_t result = erhai_wifi_mhi_probe(regs);
        if (result) {
            snprintf(line, sizeof line, "MHI MMIO=%u LEN=%x ST=%08x VER=%08x BHI=%x BHIE=%x EE=%x",
                     result, regs[0], regs[1], regs[2], regs[3], regs[4], regs[5]);
            drawLine(line, top - rowHeight);
        }
    }
    if ((vrmRead >> 40) == 2 && erhai_wifi_vrm_millivolts) {
        unsigned voltage[9];
        for (unsigned i = 0; i < sizeof voltage / sizeof *voltage; ++i)
            voltage[i] = erhai_wifi_vrm_millivolts(i);
        const uint64_t board = erhai_wifi_board_status ? erhai_wifi_board_status() : 0;
        const int used = snprintf(line, sizeof line, "VRM mV %u/%u/%u/%u/%u/%u/%u/%u/%u",
                                  voltage[0], voltage[1], voltage[2], voltage[3], voltage[4], voltage[5],
                                  voltage[6], voltage[7], voltage[8]);
        if (used >= 0 && size_t(used) < sizeof line) {
            if (board) {
                const uint64_t tcs = erhai_wifi_sn4_tcs ? erhai_wifi_sn4_tcs() : 0;
                if (tcs >> 63)
                    snprintf(line + used, sizeof line - used, " MAP=%03x SN4=%u/%d/%08x TCS=%x/%u/%x/%x",
                             unsigned((board >> 32) & 0x3ff), unsigned(board >> 56),
                             int(int8_t(board >> 48)), unsigned(board), unsigned((tcs >> 56) & 0xf),
                             unsigned((tcs >> 48) & 0xff), unsigned((tcs >> 32) & 0xffff), unsigned(tcs));
                else
                    snprintf(line + used, sizeof line - used, " MAP=%03x SN4=%u/%d/%08x",
                             unsigned((board >> 32) & 0x3ff), unsigned(board >> 56),
                             int(int8_t(board >> 48)), unsigned(board));
            } else
                snprintf(line + used, sizeof line - used, " RC=%08x L=%08x", wifiSnapshot.rcId, wifiSnapshot.link);
        }
        if (erhai_wifi_cold_status) {
            uint32_t coldStage = 0, coldId = 0;
            const uint32_t cold = erhai_wifi_cold_status(&coldStage, &coldId);
            if (cold) {
                const size_t used = strlen(line);
                snprintf(line + used, sizeof line - used, " CS=%u/%u/%x", cold, coldStage, coldId);
                if (erhai_wifi_cold_bar) {
                    uint32_t command = 0;
                    const uint32_t bar = erhai_wifi_cold_bar(&command);
                    const size_t used2 = strlen(line);
                    // High bit of `command` carries whether the assignment stuck; the size is the sizing write's answer.
                    const uint32_t size = erhai_wifi_cold_bar_size ? erhai_wifi_cold_bar_size() : 0;
                    snprintf(line + used2, sizeof line - used2, " B=%x/%x/%u/%x", bar, command & 0x7fffffffu,
                             command >> 31, size);
                }
            }
        }
        drawLine(line, top + rowHeight);
    }
    const uint32_t spmi = wifi && erhai_wifi_spmi_status ? erhai_wifi_spmi_status() : 0;
    if (spmi && erhai_wifi_spmi_sample) {
        const unsigned stage = spmi >> 24;
        if (stage == 2) {
            unsigned mv[9];
            char mode[10] = {};
            for (unsigned i = 0; i < 9; ++i) {
                const uint32_t sample = erhai_wifi_spmi_sample(i);
                mv[i] = sample & 0xffff;
                mode[i] = ((spmi >> i) & 1u) ? "0123456789abcdef"[(sample >> 16) & 0xf] : '-';
            }
            snprintf(line, sizeof line, "SPMI=%03x/%03x mV %u/%u/%u/%u/%u/%u/%u/%u/%u M=%s",
                     spmi & 0x1ff, (spmi >> 9) & 0x1ff,
                     mv[0], mv[1], mv[2], mv[3], mv[4], mv[5], mv[6], mv[7], mv[8], mode);
            // Only shown once the vote path ran: 1 nothing to send, 2 voted and resampled, high bit + a code when it failed.
            if (wifi && erhai_wifi_rail_vote) {
                const uint32_t vote = erhai_wifi_rail_vote();
                if (vote) {
                    const size_t used = strlen(line);
                    snprintf(line + used, sizeof line - used, " V=%x", vote);
                }
            }
        } else {
            snprintf(line, sizeof line, "SPMI S=%u RC=%d", stage, int(int8_t(spmi)));
        }
        drawLine(line, top + 2 * rowHeight);
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
// Shared with the diagnostic formatter. Zero means no attempt.
enum class FrameMapping : uint32_t { Blocked=1, Failed, Mapped, GPU, SampleRange };

static void observeFrameMapping(uint32_t format, FrameMapping result) {
    const uint64_t observation=uint64_t(result)<<32 | format;
    __atomic_store_n(&native_legacy_frame_mapping,observation,__ATOMIC_RELAXED);
    if(format==0x62336138)
        __atomic_store_n(&native_legacy_b3a8_stage,uint32_t(result)+2,__ATOMIC_RELAXED);
}
extern "C" bool native_legacy_prepare_scanout(void);
extern "C" void native_legacy_transfer_observed(IOReturn,const void *,uint64_t);
extern "C" void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes);
extern "C" void native_legacy_retirement_observed(IOService *);
// GPU hand-off (boot-arg sheng-fb-gpu=1): the frame is offered to the privileged GPU client instead of being copied; the swap retires when the
// client reports the GPU copy done (native_legacy_gpu_complete). A refused offer or a failed copy uses the CPU copy below and is counted.
extern "C" bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height);
extern "C" void native_legacy_gpu_fallback_observed(int status);
// 32-bit BGRA, plain ('BGRA') or in Apple's lossless-compressed spelling ('&BGA', one plane): the GPU that renders the surface here writes plain rows
// either way (no compression is implemented), so the bytes are the same.
// Four-pixel lanes via clang's vector types: the kernel headers already define the NEON typedefs, and arm_neon.h conflicts with them.
typedef uint32_t native_u32x4 __attribute__((ext_vector_type(4)));
typedef uint32_t native_u32x2 __attribute__((ext_vector_type(2)));
static inline bool nativeBgra(uint32_t format,uint32_t planes) {
    return (format==0x42475241 && !planes) || (format==0x26424741 && planes<=1);
}
// This panel's compositor hands the desktop over as a two-plane surface: format 0x62336138, planes 2, a 3392x2400 frame whose allocation
// is width*height*5 - a 1-byte plane first, then the 4-byte-per-pixel BGRA plane - and the reported stride is plane 0's (3392), not the
// pixel stride. The BGRA plane therefore starts at allocation - width*height*4 and its rows are width*4 bytes.
static inline bool nativePlanarBgra(uint32_t format,uint32_t planes) {return planes==2 && format==0x62336138;}
// 0x26424741 ('&BGA') is the compositor's one-plane spelling of 8-bit BGRA. Its advertised stride can be the compressed or the plane-0
// figure, smaller than one pixel row, so the copy uses width*4 for the row pitch - the same correction a two-plane frame needs.
// Read-only view of the display controller's fetch format. The DPU's own probe reaches the host over the touch channel, which this
// workspace has no tool for; reading the two VIG pipes here puts the number on the boot page instead. Registers only, no writes.
static IOMemoryMap *dpuView=nullptr;static bool dpuViewTried=false;
static uint32_t dpuRead32(uint64_t offset) {
    if(!dpuViewTried) {
        dpuViewTried=true;
        IOMemoryDescriptor *range=IOMemoryDescriptor::withPhysicalAddress(0x0AE01000ull,0x40000,kIODirectionOutIn);
        if(range) {dpuView=range->map(kIOMapInhibitCache);range->release();}
    }
    if(!dpuView||offset+4>dpuView->getLength())return 0xFFFFFFFFu;
    return *reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uint8_t *>(dpuView->getVirtualAddress())+offset);
}
extern "C" uint32_t native_legacy_dpu_src_format(uint32_t pipe) {
    if(pipe>3)return 0xFFFFFFFFu;
    return dpuRead32(0x4000u+0x2000u*pipe+0x030u);
}
// The physical address the scanout fetches from, so the boot row can prove the pipe reads our framebuffer at all.
// Rewrite each VIG pipe's SRC_UNPACK_PATTERN so the scanout reads the surface's bytes as R,G,B,A. The compositor hands over '&BGA'
// whose pixels are stored R,G,B,A while the boot loader configured B,G,R,A, which is why blue arrived orange. The pattern is written,
// read back and only reported as applied when the value stuck: the copy path then skips its own swap, so a refused write can never
// leave the screen double-swapped.
// How many display pipes the unpack rewrite actually reached, for the boot row.
extern "C" volatile uint32_t native_legacy_dpu_pipes=0;
// How many times a pipe had to be put back to the wanted channel order.
extern "C" volatile uint32_t native_legacy_dpu_repairs=0;
static void dpuWrite32(uint64_t offset, uint32_t value) {
    if(!dpuView||offset+4>dpuView->getLength())return;
    *reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uint8_t *>(dpuView->getVirtualAddress())+offset)=value;
    __asm__ volatile("dsb sy" ::: "memory");
}
// Every fetch pipe of the display controller: VIG (layers) first, then DMA (also usable for full-screen RGB). Their block bases and the bit each
// one occupies in the mixer's FLUSH register differ, so both are carried in a table rather than derived from an index.
extern "C" uint64_t native_legacy_framebuffer_physical;
struct DpuPipe {uint32_t base;uint32_t flushBit;};
static const DpuPipe dpuPipes[]={
    {0x04000u,1u<<0},  {0x06000u,1u<<1},  {0x08000u,1u<<2},  {0x0A000u,1u<<18},
    {0x24000u,1u<<11}, {0x26000u,1u<<12}, {0x28000u,1u<<24}, {0x2A000u,1u<<25},
    {0x2C000u,1u<<13}, {0x2E000u,1u<<14},
};
static const unsigned dpuPipeCount=sizeof(dpuPipes)/sizeof(dpuPipes[0]);
static bool dpuPipePresent(unsigned index) {
    const uint32_t current=dpuRead32(dpuPipes[index].base+0x034ull);
    return current!=0xFFFFFFFFu && current!=0u;
}
extern "C" uint32_t native_legacy_dpu_scan_mask(unsigned first,unsigned last) {
    dpuRead32(0);
    const uint32_t base=uint32_t(__atomic_load_n(&native_legacy_framebuffer_physical,__ATOMIC_RELAXED));
    if(!dpuView || !base)return 0;
    uint32_t mask=0;
    for(unsigned i=first;i<last && i<dpuPipeCount;++i) {
        const uint64_t at=dpuPipes[i].base+0x014ull;
        if(at+4>dpuView->getLength())continue;
        const uint32_t address=*reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uint8_t *>(dpuView->getVirtualAddress())+at);
        if(address==base)mask|=(1u<<(i-first));
    }
    return mask;
}
extern "C" bool native_legacy_dpu_unpack_rgb(void) {
    dpuRead32(0);
    if(!dpuView)return false;
    static unsigned pattern=0;static bool parsed=false;
    if(!parsed) {parsed=true;PE_parse_boot_argn("sheng-dpu-pat",&pattern,sizeof pattern);}
    if(!pattern)return false;
    // Checked on every call: the boot loader's progress meter and the compositor both reprogram pipes, and a value written once was measured to
    // revert. Only the pipe that actually fetches the framebuffer matters, but any that answers is kept in step.
    uint32_t flush=0;
    unsigned count=0,repaired=0;
    for(unsigned i=0;i<dpuPipeCount;++i) {
        if(!dpuPipePresent(i))continue;
        ++count;
        const uint64_t at=dpuPipes[i].base+0x034ull;
        if(dpuRead32(at)==pattern)continue;
        dpuWrite32(at,pattern);
        flush|=dpuPipes[i].flushBit;
        ++repaired;
    }
    native_legacy_dpu_pipes=count;
    if(!count)return false;
    if(repaired) {
        dpuWrite32(0x15000ull+0x018ull,flush);
        dpuWrite32(0x15000ull+0x01Cull,0x1u);
        __asm__ volatile("dsb sy" ::: "memory");
        __atomic_fetch_add(&native_legacy_dpu_repairs,repaired,__ATOMIC_RELAXED);
    }
    return true;
}
// How many frames each store path handled: [0] R/B swapped on the CPU, [1] the swap was refused and the frame went out untouched,
// [2] raw copy after the scanout was switched to R,G,B,A, [3] two-plane decode. A screen that alternates between right and wrong
// colours has to show up here.
extern "C" volatile uint32_t native_legacy_copy_paths[4]={0,0,0,0};
extern "C" uint64_t native_legacy_framebuffer_physical=0;
extern "C" uint64_t native_legacy_dpu_src_address(uint32_t pipe) {
    if(pipe>3)return 0;
    if(!dpuViewTried){dpuRead32(0);}
    if(!dpuView)return 0;
    const uint64_t at=0x4000ull+0x2000ull*pipe+0x014ull;
    if(at+4>dpuView->getLength())return 0;
    return *reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uint8_t *>(dpuView->getVirtualAddress())+at);
}
// The channel order the DPU applies is SRC_UNPACK_PATTERN (0x34), not SRC_FORMAT: msm's own driver implements RGBA/BGRA by rewriting that
// register. These accessors expose the pipe's size, unpack pattern and stride so the boot row can say exactly what the scanout fetches.
extern "C" uint32_t native_legacy_dpu_read(uint32_t pipe, uint32_t offset) {
    if(pipe>3 || offset>0x1000u)return 0xFFFFFFFFu;
    return dpuRead32(0x4000u+0x2000u*pipe+offset);
}
static inline bool nativeCompressedBgra(uint32_t format,uint32_t planes) {return format==0x26424741 && planes<=1;}
// '&BGA' is not byte-for-byte BGRA: its pixels are stored R, G, B, A, so a plain copy hands the scanout red where it wants blue.
// Measured from the boot screen (a black background stayed black but the desktop's blue icons arrived orange, and shifting instead of
// swapping turned the background red). The store swaps the outer bytes and forces an opaque alpha: four operations per four pixels.
static inline bool nativeRedBlueStore(volatile void *destination,uint64_t destinationBytes,uint64_t destinationStride,
    const void *source,uint64_t sourceBytes,uint64_t sourceStride,uint32_t width,uint32_t height) {
    if(!destination || !source || !width || !height || destinationStride<(uint64_t)width*4 || sourceStride<(uint64_t)width*4 ||
       destinationBytes<destinationStride*height || sourceBytes<sourceStride*height) return false;
    const uint8_t *src=reinterpret_cast<const uint8_t *>(source);
    const uintptr_t dst=(uintptr_t)destination;
    const native_u32x4 opaque4={0xFF000000u,0xFF000000u,0xFF000000u,0xFF000000u};
    const native_u32x4 low8={0xFFu,0xFFu,0xFFu,0xFFu};
    const native_u32x4 mid8={0xFF00u,0xFF00u,0xFF00u,0xFF00u};
    for(uint32_t y=0;y<height;++y) {
        const uint32_t *line=reinterpret_cast<const uint32_t *>(src+(uint64_t)y*sourceStride);
        uint32_t *out=reinterpret_cast<uint32_t *>(dst+(uint64_t)y*destinationStride);
        uint32_t x=0;
        for(;x+4<=width;x+=4) {
            const native_u32x4 w=*reinterpret_cast<const native_u32x4 *>(line+x);
            *reinterpret_cast<native_u32x4 *>(out+x)=(((w&low8)<<16)|(w&mid8)|((w>>16)&low8))|opaque4;
        }
        for(;x<width;++x) {
            const uint32_t w=line[x];
            out[x]=(((w&0xFFu)<<16)|(w&0xFF00u)|((w>>16)&0xFFu))|0xFF000000u;
        }
    }
    return true;
}
// The BGRA plane starts at the surface base and the 1-byte plane is stored after it: 2048 + 3392*2400*4 + 3392*2400*1 = 40,706,048, the
// allocation the compositor reports. Reading from the surface's tail instead (allocation - w*h*4) starts exactly 600 rows late, which put a
// centred boot logo at 25% height on the panel.
// b3a8 is B, G and R at ten bits each plus two bits of alpha on top, packed little-endian: the low ten bits are red, the next ten
// green, the next ten blue. Measured on hardware, not assumed: the calibration card read the boot screen's background word as
// 0xD8060180 (B=640, G=384, R=384 - the blue screen) and the logo's as 0xF7ECFB7E (B=894, G=830, R=894 - white). Reading the fields
// in any other order turns that white into yellow or red, which is exactly what the earlier builds showed.
static inline bool nativePlanarStore(volatile void *destination,uint64_t destinationBytes,uint64_t destinationStride,
    const void *source,uint64_t sourceBytes,uint64_t sourceStride,uint32_t width,uint32_t height) {
    if(!destination || !source || !width || !height || width>16384 || height>16384 ||
       destinationStride<(uint64_t)width*4 || sourceStride<(uint64_t)width*4 ||
       destinationStride>UINT64_MAX/height || sourceStride>UINT64_MAX/height ||
       destinationBytes<destinationStride*height || sourceBytes<sourceStride*height) return false;
    // Five bytes per pixel: the 4-byte B/G/R plane (ten bits each, black at 0x180, white at 0x37E) then one alpha byte per pixel.
    // Converting eight million pixels one at a time cost a couple of hundred milliseconds a frame; the body now works four pixels at a
    // time - mask the three fields, subtract the black level saturating at zero, halve, merge into the BGRX word. Frames whose alpha is
    // fully opaque (the common case) skip the multiply entirely.
    const uint64_t colourBytes=(uint64_t)width*4*height;
    const uint8_t *alphaPlane=nullptr;
    if(sourceBytes>=colourBytes+(uint64_t)width*height)alphaPlane=reinterpret_cast<const uint8_t *>(source)+colourBytes;
    const uint8_t *const srcBytes=reinterpret_cast<const uint8_t *>(source);
    const uintptr_t dst=(uintptr_t)destination;
    const native_u32x4 mask={0x3FFu,0x3FFu,0x3FFu,0x3FFu};
    const native_u32x4 black={0x180u,0x180u,0x180u,0x180u};
    const native_u32x4 zero={0u,0u,0u,0u};
    const native_u32x4 opaque={0xFF000000u,0xFF000000u,0xFF000000u,0xFF000000u};
    for(uint32_t y=0;y<height;++y) {
        const uint32_t *line=reinterpret_cast<const uint32_t *>(srcBytes+(uint64_t)y*sourceStride);
        const uint8_t *alphaLine=alphaPlane?alphaPlane+(uint64_t)y*width:nullptr;
        uint32_t *out=reinterpret_cast<uint32_t *>(dst+(uint64_t)y*destinationStride);
        uint32_t x=0;
        for(;x+4<=width;x+=4) {
            const bool opaqueGroup=!alphaLine||*reinterpret_cast<const uint32_t *>(alphaLine+x)==0xFFFFFFFFu;
            if(!opaqueGroup) {
                for(uint32_t k=0;k<4;++k) {
                    const uint32_t word=line[x+k];
                    uint32_t r=((word&0x3FFu)>0x180u)?(((word&0x3FFu)-0x180u)>>1):0u;
                    uint32_t g=(((word>>10)&0x3FFu)>0x180u)?((((word>>10)&0x3FFu)-0x180u)>>1):0u;
                    uint32_t b=(((word>>20)&0x3FFu)>0x180u)?((((word>>20)&0x3FFu)-0x180u)>>1):0u;
                    if(r>255)r=255; if(g>255)g=255; if(b>255)b=255;
                    const uint32_t a=uint32_t(alphaLine[x+k])+1u;
                    r=(r*a)>>8; g=(g*a)>>8; b=(b*a)>>8;
                    out[x+k]=0xFF000000u|r|(g<<8)|(b<<16);
                }
                continue;
            }
            const native_u32x4 w=*reinterpret_cast<const native_u32x4 *>(line+x);
            native_u32x4 r=(w&mask)-black; r=__builtin_elementwise_max(r,zero);
            native_u32x4 g=((w>>10)&mask)-black; g=__builtin_elementwise_max(g,zero);
            native_u32x4 b=((w>>20)&mask)-black; b=__builtin_elementwise_max(b,zero);
            r=r>>1; g=g>>1; b=b>>1;
            *reinterpret_cast<native_u32x4 *>(out+x)=(r|(g<<8))|((b<<16)|opaque);
        }
        for(;x<width;++x) {
            const uint32_t word=line[x];
            uint32_t r=((word&0x3FFu)>0x180u)?(((word&0x3FFu)-0x180u)>>1):0u;
            uint32_t g=(((word>>10)&0x3FFu)>0x180u)?((((word>>10)&0x3FFu)-0x180u)>>1):0u;
            uint32_t b=(((word>>20)&0x3FFu)>0x180u)?((((word>>20)&0x3FFu)-0x180u)>>1):0u;
            if(r>255)r=255; if(g>255)g=255; if(b>255)b=255;
            if(alphaLine) {
                const uint32_t a=uint32_t(alphaLine[x])+1u;
                r=(r*a)>>8; g=(g*a)>>8; b=(b*a)>>8;
            }
            out[x]=0xFF000000u|r|(g<<8)|(b<<16);
        }
    }
    return true;
}
static inline uint64_t nativePlanarOffset(uint64_t allocation,uint32_t width,uint32_t height) {
    (void)allocation;(void)height;
    return 0;
}
// sheng-fb-cal=1 turns the frame into a calibration card: four 600-row bands, each showing the same source rows (the boot logo's) decoded
// four different ways - raw bytes, byte-reversed, 10-bit with red in the low bits, 10-bit with blue in the low bits - plus eight 32x32 palette
// squares in the top-right corner written as destination words this code picks (black, blue, green, red, white, grey, cyan, magenta).
// One photograph then says both how the panel reads what we store and which source decode is the right one: the band whose logo is white on
// black wins. Nothing here depends on the boot page's renderer.
static inline uint32_t nativeDecodePixel(uint32_t word,uint32_t mode) {
    switch(mode) {
        case 0: return word;
        case 1: return ((word>>24)&0xFFu)|(((word>>16)&0xFFu)<<8)|(((word>>8)&0xFFu)<<16)|0xFF000000u;
        case 2: {const uint32_t r=word&0x3FFu,g=(word>>10)&0x3FFu,b=(word>>20)&0x3FFu;
                 return ((b>>2)&0xFFu)|(((g>>2)&0xFFu)<<8)|(((r>>2)&0xFFu)<<16)|0xFF000000u;}
        case 3: {const uint32_t b=word&0x3FFu,g=(word>>10)&0x3FFu,r=(word>>20)&0x3FFu;
                 return ((b>>2)&0xFFu)|(((g>>2)&0xFFu)<<8)|(((r>>2)&0xFFu)<<16)|0xFF000000u;}
        default: return word;
    }
}
static void nativeCalibrationBands(volatile void *destination,uint64_t destinationBytes,uint64_t destinationStride,uint32_t width,uint32_t height,
    const void *source,uint64_t sourceBytes,uint64_t sourceStride) {
    if(!destination || !source || !width || !height || destinationStride<(uint64_t)width*4 || sourceStride<(uint64_t)width*4 ||
       destinationBytes<destinationStride*height || sourceBytes<sourceStride*height) return;
    const uintptr_t dst=(uintptr_t)destination,src=(uintptr_t)source;
    const uint32_t bandHeight=height/4;
    if(!bandHeight)return;
    const uint32_t firstRow=(height>bandHeight*2)?(height-bandHeight*2):0;   // the logo sits around the middle of the boot screen
    for(uint32_t band=0;band<4;++band) {
        for(uint32_t y=0;y<bandHeight;++y) {
            const uint32_t sourceRow=firstRow+(y<bandHeight?y:0);
            if(sourceRow>=height)break;
            const volatile uint32_t *line=reinterpret_cast<const volatile uint32_t *>(src+(uint64_t)sourceRow*sourceStride);
            volatile uint32_t *out=reinterpret_cast<volatile uint32_t *>(dst+(uint64_t)(band*bandHeight+y)*destinationStride);
            for(uint32_t x=0;x<width;++x)out[x]=nativeDecodePixel(line[x],band);
        }
    }
    const uint32_t palette[8]={0xFF000000u,0xFFFF0000u,0xFF00FF00u,0xFF0000FFu,0xFFFFFFFFu,0xFF808080u,0xFF00FFFFu,0xFFFF00FFu};
    for(uint32_t i=0;i<8 && (i+1)*32<=width;++i) {
        const uint32_t left=width-(8-i)*32;
        for(uint32_t y=0;y<32;++y) {
            volatile uint32_t *out=reinterpret_cast<volatile uint32_t *>(dst+(uint64_t)y*destinationStride+left);
            for(uint32_t x=0;x<32;++x)out[x]=palette[i];
        }
    }
}
// sheng-fb-cal=2 draws a bit card instead of a picture: a mid-grey field, four 192x192 reference patches written as destination words
// (blue, red, white, green in BGRA byte order), then two rows of 32 96x96 squares spelling - most significant bit first, white = 1 - the
// source word at the frame's top-left corner and at its centre. Bits are read off a photograph, so the source encoding is measured rather
// than guessed, and the patches say how the panel reads what we store without depending on any assumption about colour.
// sheng-fb-cal=3 paints a byte card: eight full-height bars whose 32-bit words each light exactly one source byte (plus black, white, and a
// two-byte pair). Photographing it says which byte the scanout turns into red, green and blue - a measurement of the whole path, not a guess
// from desktop icons, and it survives whatever white balance the camera applies because the question asked is only "which channel is bright".
static void nativeByteCard(volatile void *destination,uint64_t destinationBytes,uint64_t destinationStride,uint32_t width,uint32_t height) {
    if(!destination || !width || !height || destinationStride<(uint64_t)width*4 || destinationBytes<destinationStride*height) return;
    uint32_t *const base=reinterpret_cast<uint32_t *>(const_cast<void *>(destination));
    const uint32_t pitch=uint32_t(destinationStride/4);
    static const uint32_t bars[8]={0x00000000u,0xFFFFFFFFu,0x000000FFu,0x0000FF00u,0x00FF0000u,0xFF000000u,0x0000FFFFu,0x00FFFF00u};
    for(uint32_t y=0;y<height;++y) {
        uint32_t *out=base+(uint64_t)y*pitch;
        for(uint32_t x=0;x<width;++x) {
            // Bars run left to right; the leftmost eighth is bar 0, so a photograph reads them in order.
            uint32_t index=x/(width/8?width/8:1);
            if(index>7)index=7;
            out[x]=bars[index];
        }
    }
}
static void nativeBitCard(volatile void *destination,uint64_t destinationBytes,uint64_t destinationStride,uint32_t width,uint32_t height,
    const void *source,uint64_t sourceBytes,uint64_t sourceStride) {
    if(!destination || !source || !width || !height || destinationStride<(uint64_t)width*4 || sourceStride<(uint64_t)width*4 ||
       destinationBytes<destinationStride*height || sourceBytes<sourceStride*height) return;
    // Every store goes through a uint32_t pointer, so the row stride is divided once here and pixel offsets stay in pixels.
    uint32_t *const base=reinterpret_cast<uint32_t *>(const_cast<void *>(destination));
    const uint32_t pitch=uint32_t(destinationStride/4);
    for(uint32_t y=0;y<height;++y) {
        uint32_t *out=base+(uint64_t)y*pitch;
        for(uint32_t x=0;x<width;++x)out[x]=0xFF808080u;
    }
    const uint32_t refColours[4]={0xFFFF0000u,0xFF0000FFu,0xFFFFFFFFu,0xFF00FF00u};
    for(uint32_t i=0;i<4;++i) {
        const uint32_t left=64+i*256;
        if(left+192>width)break;
        for(uint32_t y=2050;y<2242 && y<height;++y) {
            uint32_t *out=base+(uint64_t)y*pitch+left;
            for(uint32_t x=0;x<192;++x)out[x]=refColours[i];
        }
    }
    uint32_t words[4]={0,0,0,0};
    const uint32_t probeX[4]={0,width/2,width/4,(width*3)/4};
    const uint32_t probeY[4]={0,height/2,height/4,(height*3)/4};
    for(uint32_t i=0;i<4;++i) {
        const uint64_t at=(uint64_t)probeY[i]*sourceStride+(uint64_t)probeX[i]*4;
        if(at+4<=sourceBytes)memcpy(&words[i],reinterpret_cast<const unsigned char *>(source)+at,4);
    }
    // Two rows per word, sixteen 192x192 squares each: half the squares per row and twice the size, so a photograph cannot lose
    // a bit to the blur at a boundary.
    for(uint32_t wordIndex=0;wordIndex<4;++wordIndex) {
        for(uint32_t half=0;half<2;++half) {
            const uint32_t top=200+(wordIndex*2+half)*230;
            const uint32_t shift=half?16:0;
            for(uint32_t bit=0;bit<16;++bit) {
                const uint32_t colour=((words[wordIndex]>>(31-(shift+bit)))&1u)?0xFFFFFFFFu:0xFF000000u;
                const uint32_t left=bit*192;
                for(uint32_t y=0;y<192;++y) {
                    if(top+y>=height)break;
                    uint32_t *out=base+(uint64_t)(top+y)*pitch+left;
                    for(uint32_t x=0;x<192 && left+x<width;++x)out[x]=colour;
                }
            }
        }
    }
}
class NativeLegacyDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(NativeLegacyDisplay)
    IOMemoryMap *bootMapping=nullptr;
    uint32_t scanBudget=32;
    void *shadow=nullptr;uint64_t shadowBytes=0;bool shadowValid=false;
    bool primary=false;
    bool logicalPM=false;
    bool transferred=false;
    // Every request the validator accepted and the family has not retired yet. A client may submit swap N+1 while swap N is still on the GPU
    // (int-131: swap 3 was validated during swap 2's GPU copy and one remembered pointer lost swap 2, which then never retired and left
    // every wait on it busy), so more than one can be pending.
    const OriginalLegacySwapRequest *validated[8]={};
    bool isValidated(const OriginalLegacySwapRequest *request) const {
        if(!request)return false;
        for(auto entry: validated)if(entry==request)return true;
        return false;
    }
    void removeValidated(const OriginalLegacySwapRequest *request) {for(auto &entry: validated)if(entry==request)entry=nullptr;}
    void addValidated(const OriginalLegacySwapRequest *request) {
        if(isValidated(request))return;
        for(auto &entry: validated)if(!entry){entry=request;return;}
        validated[0]=request;
    }
    const OriginalLegacySwapRequest *gpuRequest=nullptr;
    uint64_t gpuLength=0;
    bool gpuBypass=false;
    unsigned showBacklightTrace=0;
    unsigned showWifiTrace=0;
public:
    // Called by the GPU client's completion (any thread): the swap is finished on the framebuffer's work loop.
    void gpuComplete(int status) {
        struct Args {NativeLegacyDisplay *display;int status;} args={this,status};
        IOWorkLoop *loop=getWorkLoop();
        auto action=[](OSObject *,void *a0,void *,void *,void *)->IOReturn {
            Args *a=static_cast<Args *>(a0);a->display->finishGpuSwap(a->status);return kIOReturnSuccess;
        };
        if(loop)loop->runAction(action,this,&args);else finishGpuSwap(status);
    }
    void free() override {if(logicalPM){PMstop();logicalPM=false;}primary=false;OSSafeReleaseNULL(bootMapping);IOMobileFramebufferLegacy::free();}
    void stop(IOService *provider) override {
        transferred=false;for(auto &entry: validated)entry=nullptr;gpuRequest=nullptr;
        if(logicalPM){PMstop();logicalPM=false;}
        primary=false;IOMobileFramebufferLegacy::stop(provider);OSSafeReleaseNULL(bootMapping);
    }
    // The panel is already lit by the firmware's GOP framebuffer, which is the one thing the original code's power-state word (display+5840,
    // the "powered" half of the state pair next to +5836) is meant to say; the platform subclass that normally writes it is not part of this
    // port, so without it the user client's wait (selector 6) answers kIOReturnBusy forever and the compositor never presents. This is the
    // original state setter (virtual 354, the one the original code calls with this same request shape) with only the powered word named.
    void announcePoweredByFirmware() {
        struct StateRequest {uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];} request={1,0,0,1,1,{}};
        typedef int (*Setter)(void *,StateRequest *,bool);
        Setter setter=reinterpret_cast<Setter *>(*reinterpret_cast<void **>(this))[354];
        setter(this,&request,false);
    }
    bool start(IOService *provider) override {
        if(!IOMobileFramebufferLegacy::start(provider))return false;
        PE_parse_boot_argn("erhai-bl-trace",&showBacklightTrace,sizeof showBacklightTrace);
        PE_parse_boot_argn("erhai-wifi-probe",&showWifiTrace,sizeof showWifiTrace);
        if(primary && showWifiTrace==1)snapshotErhaiWifi();
        if(primary && bootMapping)announcePoweredByFirmware();
        // The panel and its backlight controller are up by now (the firmware lit both), so the brightness service starts beside the display.
        // sheng-backlight=1 gates it: a boot without the argument leaves the service out entirely.
        {if(backwardLightWanted())erhai_backlight_probe(getProvider());}
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-pm",&enabled,sizeof(enabled));
        if(!enabled)return true;
        unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
        if(enabled!=1 || phase!=4 || !provider || !bootMapping || !primary) {
            native_legacy_pm_observed(1,kIOReturnNotReady,0);IOMobileFramebufferLegacy::stop(provider);return false;
        }
        // Actual IOKit PM lifecycle for logical scanout scheduling only. GOP
        // provides no panel power switch: neither state advertises physical
        // power output, power control or a hardware power transition.
        static IOPMPowerState states[2]={};
        states[0].version=states[1].version=1;
        states[1].capabilityFlags=kIOPMDeviceUsable;
        PMinit();logicalPM=initialized;
        if(!logicalPM){native_legacy_pm_observed(1,kIOReturnNotReady,0);IOMobileFramebufferLegacy::stop(provider);return false;}
        provider->joinPMtree(this);
        IOReturn status=registerPowerDriver(this,states,2);native_legacy_pm_observed(1,status,0);
        if(status==kIOReturnSuccess){status=changePowerStateToPriv(1);native_legacy_pm_observed(2,status,1);}
        if(status!=kIOReturnSuccess){PMstop();logicalPM=false;IOMobileFramebufferLegacy::stop(provider);return false;}
        return true;
    }
    IOReturn setPowerState(unsigned long ordinal,IOService *device) override {
        if(!logicalPM)return IOMobileFramebufferLegacy::setPowerState(ordinal,device);
        if(ordinal>1 || !bootMapping){native_legacy_pm_observed(3,kIOReturnUnsupported,ordinal);return kIOReturnUnsupported;}
        native_legacy_pm_observed(3,kIOReturnSuccess,ordinal);
        IOReturn status=IOMobileFramebufferLegacy::setPowerState(ordinal,device);
        native_legacy_pm_observed(4,status,ordinal);return status;
    }
    // The explicit offline system-client experiment publishes only the real
    // GOP mode. Unknown backend calls retain their stop-with-caller guards.
    void registerService(IOOptionBits options=0) override {
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-register",&enabled,sizeof(enabled));
        if(enabled!=1)native_legacy_backend_guard(84,this,__builtin_return_address(0));
        IOService::registerService(options);native_legacy_registration_observed(this);
        startBacklightIfWanted();
    }
    // What user space asks this service to change. CoreBrightness reaches a backlight through setProperties; on a board whose display is the
    // only Apple service it might address the framebuffer instead, so the keys are counted here as well as in the brightness service.
    // A client that dims through this service reaches it through any of the property entry points, so all of them are counted here before
    // the original code runs: the whole dictionary CoreBrightness normally uses, and the single-key form a quieter client may use instead.
    void noteDisplayKey(const char *key, OSObject *value) {
        if(!key)return;
        if(!strcmp(key,"brightness")) {
            native_legacy_display_props_by_key[0]=native_legacy_display_props_by_key[0]+1;
            OSNumber *number=OSDynamicCast(OSNumber,value);
            if(number)native_legacy_display_props_by_key[3]=number->unsigned32BitValue();
        } else if(!strcmp(key,"brightness-nits")) {
            __atomic_fetch_add(&erhai_display_nits_requests, 1, __ATOMIC_RELAXED);
        } else if(!strcmp(key,"backlight-level")) {
            native_legacy_display_props_by_key[1]=native_legacy_display_props_by_key[1]+1;
            OSNumber *number=OSDynamicCast(OSNumber,value);
            if(number)native_legacy_display_props_by_key[3]=number->unsigned32BitValue();
        } else {
            native_legacy_display_props_by_key[2]=native_legacy_display_props_by_key[2]+1;
        }
    }
    using IOService::setProperty;
    bool setProperty(const char *key,OSObject *value) override {
        native_legacy_display_props_calls=native_legacy_display_props_calls+1;noteDisplayKey(key,value);
        return IOService::setProperty(key,value);
    }
    bool setProperty(const OSSymbol *key,OSObject *value) override {
        native_legacy_display_props_calls=native_legacy_display_props_calls+1;if(key)noteDisplayKey(key->getCStringNoCopy(),value);
        return IOService::setProperty(key,value);
    }
    bool setProperty(const OSString *key,OSObject *value) override {
        native_legacy_display_props_calls=native_legacy_display_props_calls+1;if(key)noteDisplayKey(key->getCStringNoCopy(),value);
        return IOService::setProperty(key,value);
    }
    IOReturn setProperties(OSObject *properties) override {
        native_legacy_display_props_calls=native_legacy_display_props_calls+1;
        OSDictionary *dictionary=OSDynamicCast(OSDictionary,properties);
        if(dictionary) {
            if(dictionary->getObject("brightness"))native_legacy_display_props_keys|=1;
            if(dictionary->getObject("FadePeriod"))native_legacy_display_props_keys|=2;
            if(dictionary->getObject("IODisplayParameters"))native_legacy_display_props_keys|=4;
            OSObject *brightness=dictionary->getObject("brightness");
            OSNumber *number=brightness?OSDynamicCast(OSNumber,brightness):nullptr;
            if(number)native_legacy_display_props_by_key[3]=number->unsigned32BitValue();
            if(brightness)native_legacy_display_props_by_key[0]=native_legacy_display_props_by_key[0]+1;
            if(dictionary->getObject("backlight-level"))native_legacy_display_props_by_key[1]=native_legacy_display_props_by_key[1]+1;
            if(dictionary->getObject("brightness-nits"))
                __atomic_fetch_add(&erhai_display_nits_requests, 1, __ATOMIC_RELAXED);
        }
        return IOMobileFramebufferLegacy::setProperties(properties);
    }
    bool isMainDisplay() override {return primary;}
    // A swap the client submitted while the previous one was still on its way (transferred) is not kicked by the family again: without the
    // re-kick after each retirement it waited for the next submission (int-143: every offer came one frame late, a still screen showed the
    // previous frame until the user touched it again). A retirement inside a kick only asks the running kick to loop.
    bool kicking=false,rekick=false;
    // The brightness service is a child of the platform expert, which is not guaranteed to be published when the display starts; the probe
    // therefore reports "not yet" and each of the first swaps asks again. Bounded so a platform that never answers costs nothing per frame.
    bool backlightAsked=false,backlightDone=false;
    unsigned backlightTries=0;
    void startBacklightIfWanted() {
        if(backlightDone)return;
        if(!backlightAsked) {
            backlightAsked=true;
            if(!backwardLightWanted()){backlightDone=true;return;}
        }
        if(backlightTries>=8){backlightDone=true;return;}
        ++backlightTries;
        erhai_backlight_probe(getProvider());
        if(__atomic_load_n(&erhai_backlight_stats[0],__ATOMIC_RELAXED)==1){
            // QuartzCore decides CADeviceHasBacklight from the display it knows; on this OS version that answer may come from the
            // framebuffer service rather than from the backlight service, and a slider behind a false answer only moves its own value.
            // Published only once the backlight service is actually running, because a display that claims a backlight with no service
            // behind it is what stalls the render server waiting for the libEDR notification.
            setProperty("backlight-control",true);
            backlightDone=true;
        }
    }
    void kickSwapQueue() override {
        startBacklightIfWanted();
        if(kicking){rekick=true;return;}
        kicking=true;
        do {
            rekick=false;
            kickOnce();
            gpuBypass=false;
        } while(rekick && !transferred);
        kicking=false;
    }
    void kickOnce() {
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-transfer",&enabled,sizeof(enabled));
        if(enabled!=1 || transferred || !logicalPM || !bootMapping || !primary)return;
        const OriginalLegacySwapRequest *request=pendingSwapRequest();
        if(!request || !isValidated(request))return;
        // This bounded first-frame transfer preserves the original queue's
        // resource ownership. Separately gated retirement follows the copy;
        // neither path signals a hardware fence, announces a vblank or
        // claims general producer synchronization.
        // The owned GPU instrument completes its work before submission.
        // The separate original software-renderer experiment uses completed
        // synchronous CPU surfaces, with no GPU or display fence fabricated.
        OSObject *surface=nullptr;
        memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+2624,sizeof(surface));
        unsigned pageHold=0;
        PE_parse_boot_argn("sheng-fb-page",&pageHold,sizeof pageHold);
        if(!surface) {
            // Validated blank swap (all layers disabled over black): solid-fill the actual GOP.
            PE_Video blank={};
            uint32_t bw=0,bh=0;getDisplayDimensions(&bw,&bh);
            uint64_t blankLength=(uint64_t)bw*bh*4;
            if(PE_current_console(&blank) || blank.v_baseAddr!=bootMapping->getPhysicalAddress() ||
               blank.v_width!=bw || blank.v_height!=bh || blank.v_depth!=32 || blank.v_rotate ||
               !native_legacy_surface_bounds(bw,bh,blank.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
                native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
            }
            if(!pageHold && !native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
            if(!native_legacy_fill_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(),blank.v_rowBytes,bw,bh,0xff000000U)) {
                native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
            }
            __asm__ volatile("dsb sy" ::: "memory");
            shadowValid=false;
            transferred=true;
            native_legacy_frame_observed(1,0,0,0,0,0);
            {const uint32_t colors[4]={0xff000000U,0,0,0};const uint64_t counts[4]={(uint64_t)bw*bh,0,0,0};native_legacy_frame_colors_observed(colors,counts,0);}
            native_legacy_transfer_observed(kIOReturnSuccess,request,blankLength);
            finishTransfer(request);
            return;
        }
        if(!surface->metaCast("IOSurface"))return;
        IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
        PE_Video video={};
        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        uint64_t length=(uint64_t)width*height*4;
        uint64_t sourceStride=native_legacy_surface_stride(surface);
        uint64_t allocation=native_legacy_surface_allocation(surface);
        // A two-plane surface (see nativePlanarBgra) is copied from its BGRA plane with that plane's own stride.
        const uint32_t surfaceFormat=native_legacy_surface_format(surface);
        const uint32_t surfacePlanes=native_legacy_surface_planes(surface);
        const bool planarTwoPlane=nativePlanarBgra(surfaceFormat,surfacePlanes);
        const uint64_t planarOffset=planarTwoPlane?nativePlanarOffset(allocation,width,height):0;
        const bool planar=planarTwoPlane && allocation>=planarOffset+(uint64_t)width*4*height;
        const bool squeezed=nativeCompressedBgra(surfaceFormat,surfacePlanes);
        const uint64_t pixelStride=planar?(uint64_t)width*4:(squeezed&&sourceStride<(uint64_t)width*4?(uint64_t)width*4:sourceStride);
        const uint64_t boundsBytes=planar?allocation-planarOffset:allocation;
        if(!memory || !memory->metaCast("IOMemoryDescriptor") ||
           memory->getLength()<(planar?planarOffset:0) ||
           !native_legacy_surface_bounds(width,height,pixelStride,(squeezed?(uint64_t)width*4*height:boundsBytes),
               memory->getLength()-(planar?planarOffset:0)) ||
           native_legacy_surface_width(surface)<width || native_legacy_surface_height(surface)<height ||
           !(nativeBgra(surfaceFormat,surfacePlanes) || planar) ||
           PE_current_console(&video) || video.v_baseAddr!=bootMapping->getPhysicalAddress() ||
           video.v_width!=width || video.v_height!=height || video.v_depth!=32 || video.v_rotate ||
           !native_legacy_surface_bounds(width,height,video.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
            if(pageHold)observeFrameMapping(surfaceFormat,FrameMapping::Blocked);
            native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
        }
        // The diagnostic renderer repaints the page over the scanout until it is told the system owns the display; the GPU path needs that as much
        // as the CPU copy (int-093: accepted swaps were GPU-copied under a page that kept drawing).
        // sheng-fb-page=1 keeps the diagnostic renderer painting over the frame: the rows stay readable while swaps succeed.
        if(!gpuBypass && !pageHold) {
            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
        }
        // sheng-fb-frames=N presents only the first N frames and then refuses the rest, which leaves the boot page in place so its rows
        // (including the plane probe) can be photographed while frames have already been accepted.
        static unsigned frameBudget = UINT32_MAX; static bool frameBudgetInit = false;
        if (!frameBudgetInit) {unsigned v = 0; PE_parse_boot_argn("sheng-fb-frames", &v, sizeof v); frameBudget = v ? v : UINT32_MAX; frameBudgetInit = true;}
        if (frameBudget == 0) {
            if(pageHold)observeFrameMapping(surfaceFormat,FrameMapping::Blocked);
            native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
        }

        // The hand-off ABI names one address and one stride, so a two-plane frame cannot be described to the GPU client yet: it is copied here.
        // Hand the GPU client the pitch the pixels actually use: the one-plane compressed spelling reports a stride smaller than a row. It is
        // offered as well once the scanout reads R,G,B,A, because then a verbatim copy is the correct output - which is what the client does.
        // The two-plane 10-bit frame stays on the CPU path: the wire record has no field that could describe its plane offset.
        if(!gpuBypass && !planar && (!squeezed || native_legacy_dpu_unpack_rgb()) &&
           native_legacy_gpu_offer(this,memory,pixelStride,width,height)) {
            if(pageHold)observeFrameMapping(surfaceFormat,FrameMapping::GPU);
            // The GPU writes the scanout memory behind the CPU's back: the differential copy's picture of it is stale from now on.
            native_legacy_swap_stage(1);
            shadowValid=false;gpuRequest=request;gpuLength=length;transferred=true;return;
        }
        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly);
        if(!source || !source->getVirtualAddress() || source->getLength()<allocation) {
            if(pageHold)observeFrameMapping(surfaceFormat,FrameMapping::Failed);
            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNoMemory,request,0);return;
        }
        if(pageHold)observeFrameMapping(surfaceFormat,FrameMapping::Mapped);
        const auto *pixels=reinterpret_cast<const unsigned char *>(source->getVirtualAddress())+planarOffset;
        const uint64_t pixelBytes=source->getLength()-planarOffset;
        if(pageHold && planar && !__atomic_load_n(&native_legacy_b3a8_ready,__ATOMIC_RELAXED)) {
            const auto *mapping=reinterpret_cast<const unsigned char *>(source->getVirtualAddress());
            const uint64_t length=source->getLength();
            const uint64_t center=(uint64_t)(height/2)*pixelStride+(uint64_t)(width/2)*4;
            const uint64_t tail=allocation-(uint64_t)width*height*4;
            uint32_t baseWord=0,tailWord=0;
            if(length>=4 && center<=length-4 && tail<=length-4-center) {
                memcpy(&baseWord,mapping+center,4);
                memcpy(&tailWord,mapping+tail+center,4);
                native_legacy_b3a8_copy[0]=uint32_t(planarOffset);
                native_legacy_b3a8_copy[1]=uint32_t(pixelStride);
                native_legacy_b3a8_copy[2]=uint32_t(sourceStride);
                native_legacy_b3a8_copy[3]=uint32_t(allocation);
                native_legacy_b3a8_copy[4]=baseWord;
                native_legacy_b3a8_copy[5]=tailWord;
                __atomic_store_n(&native_legacy_b3a8_ready,1u,__ATOMIC_RELEASE);
            } else {
                observeFrameMapping(surfaceFormat,FrameMapping::SampleRange);
            }
        }
        if(!native_legacy_copy_layout(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
            bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(pixels),
            pixelBytes,pixelStride,width,height)) {
            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
        }
        // The two content scans read every pixel again; they only describe the first frames (the probe keeps 32).
        if(scanBudget) {
            --scanBudget;
            uint64_t scan[5];
            if(native_legacy_frame_scan(reinterpret_cast<const void *>(pixels),pixelBytes,pixelStride,width,height,scan))
                native_legacy_frame_observed(0,scan[0],scan[1],scan[2],scan[3],scan[4]);
            uint32_t colors[4];uint64_t counts[4],other=0;
            if(native_legacy_frame_colors(reinterpret_cast<const void *>(pixels),pixelBytes,pixelStride,width,height,colors,counts,&other))
                native_legacy_frame_colors_observed(colors,counts,other);
        }
        // The copy path hands the scanout over only when the page is not asked to stay (sheng-fb-page=1): that call is what stops the
        // boot page's renderer, and a frame that retires is exactly what used to make the rows disappear.
        if(!pageHold && !native_legacy_prepare_scanout()) {
            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
        }
        uint64_t copyStart;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyStart));
        uint64_t stored=UINT64_MAX;
        if(squeezed) {
            // '&BGA' keeps red in the low byte. When the scanout was switched to read R,G,B,A the surface is copied untouched and the
            // GPU client can do the same; otherwise the CPU swaps red and blue on the way out. The two branches are counted so a screen
            // that alternates between correct and swapped colours can be traced to one of them.
            if(native_legacy_dpu_unpack_rgb()) {
                if(native_legacy_copy_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),
                    video.v_rowBytes,reinterpret_cast<const void *>(pixels),pixelBytes,pixelStride,width,height)) {
                    stored=length;__atomic_fetch_add(&native_legacy_copy_paths[2],1,__ATOMIC_RELAXED);
                }
            } else if(nativeRedBlueStore(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),
                video.v_rowBytes,pixels,pixelBytes,pixelStride,width,height)) {
                stored=length;__atomic_fetch_add(&native_legacy_copy_paths[0],1,__ATOMIC_RELAXED);
            } else {
                __atomic_fetch_add(&native_legacy_copy_paths[1],1,__ATOMIC_RELAXED);
            }
        } else if(planar) {
            // Two-plane frame: the pixels live in the surface's own 4-byte plane and are stored A/X-first, so reverse each pixel.
            if(nativePlanarStore(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),
                video.v_rowBytes,pixels,pixelBytes,pixelStride,width,height))stored=length;
        } else {
            // Store only what changed since the previous frame (the scanout memory is slow device memory).
            uint64_t need=(uint64_t)width*height*4;
            // Differential copy is opt-in (sheng-fb-diff=1): on hardware it reads the whole source every frame and was not faster
            // than the plain copy (143-285 ms per swap either way), and the first boots with it were followed by an unresponsive
            // lock screen that disappeared with the plain copy (int-005).
            static int diffOff=-1;
            if(diffOff<0){unsigned v=0;PE_parse_boot_argn("sheng-fb-diff",&v,sizeof v);diffOff=(v!=1);}
            if(!diffOff && !shadow && need<=(64ull<<20)){shadow=IOMallocAligned((vm_size_t)need,16384);if(shadow){shadowBytes=need;shadowValid=false;}}
            if(!diffOff && shadow && shadowBytes>=need)
                stored=native_legacy_copy_diff(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                    bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(pixels),
                    pixelBytes,pixelStride,width,height,shadow,shadowValid);
            if(stored!=UINT64_MAX)shadowValid=true;
            if(stored==UINT64_MAX) {
                shadowValid=false;
                if(!native_legacy_copy_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                    bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(pixels),
                    pixelBytes,pixelStride,width,height)) {
                    OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
                }
                stored=length;
            }
        }
        if(stored==UINT64_MAX) {OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;}
        __asm__ volatile("dsb sy" ::: "memory");
        {
            static int calibration=-1;
            if(calibration<0){unsigned v=0;PE_parse_boot_argn("sheng-fb-cal",&v,sizeof v);calibration=(int)v;}
            if(calibration==1)nativeCalibrationBands(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),
                video.v_rowBytes,width,height,pixels,pixelBytes,pixelStride);
            else if(calibration==2)nativeBitCard(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),
                video.v_rowBytes,width,height,pixels,pixelBytes,pixelStride);
            else if(calibration==3)nativeByteCard(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),
                video.v_rowBytes,width,height);
            else if(calibration==4) {
                // Left half only: the right half keeps the frame that was just copied, so one photograph shows the same scanout mapping applied
                // to known bytes (left) and to the desktop (right).
                const uint32_t half=width/2;
                nativeByteCard(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),
                    video.v_rowBytes,half,height);
            }
        }
        {uint64_t copyEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,stored);}
        // Read the source while its IOMemoryMap still owns the virtual address.
        // The high-byte frequency describes bytes, not the pixel format.
        if(pixelBytes>=8) {
            uint64_t sampled=0,opaque=0;const uint64_t count=pixelBytes/4;
            const uint64_t step=(count/4096)?(count/4096):1;
            for(uint64_t i=0;i<count && sampled<4096;i+=step) {
                uint32_t value=0;memcpy(&value,reinterpret_cast<const unsigned char *>(pixels)+i*4,4);
                if((value>>24)==0xFF)++opaque;
                ++sampled;
            }
            native_legacy_plane_probe[0]=sampled?uint32_t(opaque*1000/sampled):0;
            {uint32_t first=0;memcpy(&first,pixels,4);native_legacy_plane_probe[1]=first;}
            native_legacy_plane_probe[2]=(uint32_t)width|((uint32_t)height<<16);
            // The mode the copy writes into: a mismatch with the surface geometry is what a band of untouched scanout looks like.
            native_legacy_plane_probe[3]=(uint32_t)video.v_width|((uint32_t)video.v_height<<16);
            // First pixel of the second row: with the right stride it is the row below, so a wrong stride shows up as an unrelated value.
            native_legacy_plane_probe[4]=0;
            if(pixelStride+4<=pixelBytes){uint32_t second=0;memcpy(&second,pixels+pixelStride,4);native_legacy_plane_probe[4]=second;}
        }
        OSSafeReleaseNULL(source);transferred=true;
        if (frameBudget != UINT32_MAX && frameBudget) --frameBudget;
        if(showBacklightTrace==1 || showWifiTrace==1)drawErhaiTrace(bootMapping,showWifiTrace==1);
        native_legacy_transfer_observed(kIOReturnSuccess,request,length);
        finishTransfer(request);
    }
    // The GPU client reported its copy (status 0) or lost it. Success retires the swap like a finished copy; anything else uses the CPU copy.
    void finishGpuSwap(int status) {
        const OriginalLegacySwapRequest *request=gpuRequest;
        if(!request)return;
        gpuRequest=nullptr;
        if(status==0) {
            if(showBacklightTrace==1 || showWifiTrace==1)drawErhaiTrace(bootMapping,showWifiTrace==1);
            native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);
            finishTransfer(request,true);return;
        }
        native_legacy_gpu_fallback_observed(status);
        transferred=false;gpuBypass=true;kickSwapQueue();
    }
    // Separately gated retirement after a real scanout store, shared by copied and blank frames.
    void finishTransfer(const OriginalLegacySwapRequest *request,bool force=false) {
        unsigned retire=0,cpuPresent=0;
        PE_parse_boot_argn("offline-legacy-retire",&retire,sizeof(retire));
        PE_parse_boot_argn("offline-legacy-cpu-present",&cpuPresent,sizeof(cpuPresent));
        if(retire==1 || cpuPresent==1 || force) {
            // Only after the real copy and store barrier: select the actual
            // pending head and let the unchanged family release it and wake
            // waiters. This reports memory scanout completion, not a panel
            // vblank or hardware fence. Producer completion must precede
            // submission; this does not implement asynchronous GPU sync.
            if(!activateOnlyPendingSwap(request))return;
            removeValidated(request);
            IOMobileFramebufferLegacy::completeCurrentSwap();
            native_legacy_retirement_observed(this);
            if (erhai_wifi_mhi_frame_retired) erhai_wifi_mhi_frame_retired();
            // The unchanged family has retired this generation and released
            // its current reference. Permit the next independently validated
            // single pending frame. Keep the latch set while completion can
            // reenter this method, and whenever retirement remains disabled.
            transferred=false;
            kickSwapQueue();
        }
    }
    IOReturn collectCompletionReports(uint32_t,void *,uint32_t *count,uint32_t) override {
        // The original completion helper passes null optional outputs and
        // ignores this IOReturn. GOP exposes no hardware completion telemetry.
        if(count)*count=0;
        return kIOReturnUnsupported;
    }
    bool validateSwap(const OriginalLegacySwapRequest *request) override {
        // Qualified original request fields are packed; use memcpy for each
        // access. Accept only one full-frame, untransformed, nonplanar BGRA
        // surface with real original backing memory. No generic capability
        // or success is supplied for other layer/format/geometry contracts.
        auto bytes=reinterpret_cast<const unsigned char *>(request);
        auto word=[&](unsigned offset){uint32_t value=0;memcpy(&value,bytes+offset,4);return value;};
        OSObject *surface=nullptr;unsigned reason=1;bool accepted=false;
        bool hasSurfaceFormat=false;
        uint32_t surfaceFormat=0,surfacePlanes=0;
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-validate",&enabled,sizeof(enabled));
        if(enabled==1 && logicalPM && primary && bootMapping && request) {
            reason=2;OSObject *surfaces[4]={};memcpy(surfaces,bytes+2624,sizeof(surfaces));surface=surfaces[0];
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            hasSurfaceFormat=surface && surface->metaCast("IOSurface");
            if(hasSurfaceFormat) {
                surfaceFormat=native_legacy_surface_format(surface);
                surfacePlanes=native_legacy_surface_planes(surface);
            }
            if(hasSurfaceFormat && !surfaces[1] && !surfaces[2] && !surfaces[3] &&
               native_legacy_single_layer_state(word(792),word(796),word(800))) {
                reason=3;bool rectangles=true;
                const unsigned rectOffsets[]={17,81};
                for(unsigned offset: rectOffsets) {
                    uint32_t rect[4]={};memcpy(rect,bytes+offset,sizeof(rect));
                    rectangles=rectangles && rect[0]==0 && rect[1]==0 && rect[2]==width && rect[3]==height;
                }
                bool options=true;for(unsigned offset=804;offset<=812;offset+=4)options=options && word(offset)==0;
                if(width && height && rectangles && options && word(816)==width && word(820)==height) {
                    reason=4;
                    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
                    // A surface larger than the display (rows or lines padded to the GPU's alignment) is accepted: only the visible rectangle,
                    // which the request's rectangles already name as the whole display, is copied. A two-plane frame is bounded on its BGRA
                    // plane: the reported stride is plane 0's and is smaller than one BGRA row, so bounding it with that stride would refuse
                    // every desktop frame (the surface_bounds contract wants stride >= width*4).
                    const bool planar=nativePlanarBgra(surfaceFormat,surfacePlanes);
                    const uint64_t allocation=native_legacy_surface_allocation(surface);
                    const uint64_t planarOffset=planar?nativePlanarOffset(allocation,width,height):0;
                    const bool planarFit=planar && allocation>=planarOffset+(uint64_t)width*4*height;
                    const uint64_t boundsStride=planarFit?(uint64_t)width*4:native_legacy_surface_stride(surface);
                    const uint64_t boundsBytes=planarFit?allocation-planarOffset:allocation;
                    const uint64_t boundsOffset=planarFit?planarOffset:0;
                    // The one-plane compressed spelling carries plain rows but reports a stride smaller than a pixel row, so its bounds are
                    // taken at width*4; the copy below bounds the descriptor itself and refuses when the rows do not fit.
                    const bool squeezed=nativeCompressedBgra(surfaceFormat,surfacePlanes);
                    const uint64_t squeezedStride=squeezed&&boundsStride<(uint64_t)width*4?(uint64_t)width*4:boundsStride;
                    native_legacy_surface_rejected(native_legacy_surface_width(surface),native_legacy_surface_height(surface),
                        native_legacy_surface_format(surface),native_legacy_surface_planes(surface),native_legacy_surface_stride(surface),
                        native_legacy_surface_allocation(surface),memory?memory->getLength():0);
                    if(native_legacy_surface_width(surface)>=width && native_legacy_surface_height(surface)>=height &&
                       (nativeBgra(surfaceFormat,surfacePlanes) || planarFit) &&
                       memory && memory->metaCast("IOMemoryDescriptor") &&
                       memory->getLength()>=boundsOffset &&
                       (squeezed? memory->getLength()>=boundsOffset+(uint64_t)width*4*height
                                : native_legacy_surface_bounds(width,height,squeezedStride,
                                      boundsBytes,memory->getLength()-boundsOffset))) {
                        reason=0;accepted=true;
                    }
                }
            }
        }
        if(!accepted && reason==2 && !surface && enabled==1) {
            // No surface in any slot and every updated layer disabled over black: present a blank screen.
            OSObject *none[4]={};memcpy(none,bytes+2624,sizeof(none));
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            bool options=true;for(unsigned offset=804;offset<=812;offset+=4)options=options && word(offset)==0;
            if(!none[0] && !none[1] && !none[2] && !none[3] && width && height && options &&
               word(816)==width && word(820)==height && native_legacy_blank_state(word(792),word(796),word(800))) {
                reason=5;accepted=true;
            }
        }
        if(hasSurfaceFormat) {
            const uint64_t observation=uint64_t(reason+1)<<48 | uint64_t(surfacePlanes&0xffff)<<32 | surfaceFormat;
            __atomic_store_n(&native_legacy_frame_validation,observation,__ATOMIC_RELAXED);
            if(surfaceFormat==0x62336138)
                __atomic_store_n(&native_legacy_b3a8_stage,accepted?2u:1u,__ATOMIC_RELAXED);
        }
        if(accepted)addValidated(request);else removeValidated(request);
        native_legacy_swap_validation_observed(accepted,reason,request,surface);return accepted;
    }
    // The original slot-188 caller passes a uint32_t output and consumes an
    // IOReturn. Its implementation assumes an AppleARMIODevice provider.
    // Query our actual generic provider instead; GOP supplies no dot pitch.
    IOReturn getDotPitch(uint32_t *pitch) override {
        if(!pitch)return kIOReturnBadArgument;
        *pitch=0;IOService *provider=getProvider();if(!provider)return kIOReturnNotReady;
        OSObject *property=provider->getProperty("dot-pitch");
        if(!property)return kIOReturnNotFound;
        OSData *data=OSDynamicCast(OSData,property);
        if(!data || data->getLength()!=sizeof(*pitch))return kIOReturnBadArgument;
        memcpy(pitch,data->getBytesNoCopy(),sizeof(*pitch));return kIOReturnSuccess;
    }
    // Selector 74 enumerates optional frame-info trace keys, not display
    // modes. This backend implements no trace-key subscription contract.
    IOReturn supportedFrameInfo(uint32_t,uint32_t *count,char *key,uint32_t *mask) override {
        if(!count || !key || !mask)return kIOReturnBadArgument;
        *count=0;*mask=0;bzero(key,64);return kIOReturnUnsupported;
    }
    IOReturn newUserClient(task_t task,void *security,UInt32 type,IOUserClient **client) override {
        native_legacy_client_enter(task,type);
        IOReturn status=IOMobileFramebufferLegacy::newUserClient(task,security,type,client);
        native_legacy_client_observed(status,status==kIOReturnSuccess && client?*client:nullptr);return status;
    }
    bool startHardware() override {
        unsigned enabled=0;
        PE_parse_boot_argn("offline-legacy-gop",&enabled,sizeof(enabled));
        if(enabled!=1)return false;
        PE_Video video={};IOService *provider=getProvider();
        if(!provider || PE_current_console(&video) || !video.v_baseAddr ||
           !video.v_width || !video.v_height || video.v_depth!=32 || video.v_rotate ||
           video.v_width>16384 || video.v_height>16384 || video.v_rowBytes<video.v_width*4 ||
           video.v_rowBytes>UINT64_MAX/video.v_height)return false;
        // The framebuffer is written pixel by pixel, so the mapping's memory attributes decide the frame time: fully uncached stores
        // measured 512 ms for one 32 MB frame (63 MB/s) because every store is its own bus transaction. Write-combining lets the CPU
        // merge a row into bursts; it falls back to the old mapping when the platform refuses it.
        unsigned combine=1;PE_parse_boot_argn("sheng-fb-wc",&combine,sizeof combine);
        IOMemoryMap *mapping=combine?provider->mapDeviceMemoryWithIndex(0,kIOMapWriteCombineCache):nullptr;
        if(!mapping)mapping=provider->mapDeviceMemoryWithIndex(0,kIOMapInhibitCache);
        if(!mapping)return false;
        bool valid=mapping->getVirtualAddress() && mapping->getPhysicalAddress()==video.v_baseAddr &&
                   mapping->getLength()==video.v_rowBytes*video.v_height;
        if(valid) {
            installBootDimensions((uint32_t)video.v_width,(uint32_t)video.v_height);
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            valid=width==video.v_width && height==video.v_height;
            if(valid) {
                OSSafeReleaseNULL(bootMapping);bootMapping=mapping;mapping=nullptr;primary=video.v_display==1;
                native_legacy_framebuffer_physical=bootMapping->getPhysicalAddress();
                valid=native_legacy_gop_mapping_observed(this,bootMapping,width,height);
            }
        }
        OSSafeReleaseNULL(mapping);return valid;
    }
#define LEAF(n) __attribute__((noreturn,noinline)) void opaque##n() override { native_legacy_backend_guard(n,this,__builtin_return_address(0)); }
    LEAF(211)
    LEAF(245)
    LEAF(246)
    LEAF(306)
    LEAF(307)
    LEAF(338)
    LEAF(345)
#undef LEAF
};
OSDefineMetaClassAndStructors(NativeLegacyDisplay,IOMobileFramebufferLegacy)
IOService *native_legacy_display_allocate(void) {return new NativeLegacyDisplay;}
extern "C" void native_legacy_gpu_complete(void *display,int status) {if(display)static_cast<NativeLegacyDisplay *>(display)->gpuComplete(status);}
// The brightness service shares this translation unit so its metaclass is registered by the same preModLoad/postModLoad window.
#include "ErhaiBacklight.inc"
