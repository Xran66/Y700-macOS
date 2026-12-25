// SPDX-License-Identifier: BSD-2-Clause-Patent
// elden-haptic: Zero-sudo CLI trigger & telemetry reader for Lenovo Legion Y700 Gen 4
// dual AW86937 linear haptic actuators (ErhaiButtons / EldenHaptics).
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s status\n"
            "  %s pulse [light|medium|heavy|1|2|3] [--motor left|right|both] [--gain 1..96]\n",
            prog, prog);
}

static uint32_t read_u32_prop(io_service_t svc, CFStringRef key) {
    CFTypeRef ref = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    uint32_t val = 0;
    if (ref) {
        if (CFGetTypeID(ref) == CFNumberGetTypeID()) {
            CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt32Type, &val);
        } else if (CFGetTypeID(ref) == CFBooleanGetTypeID()) {
            val = CFBooleanGetValue((CFBooleanRef)ref) ? 1u : 0u;
        }
        CFRelease(ref);
    }
    return val;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        usage(argv[0]);
        return 2;
    }

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ErhaiButtons"));
    if (!svc) {
        fprintf(stderr, "ERROR: ErhaiButtons IOKit service not found\n");
        return 1;
    }

    if (strcmp(argv[1], "status") == 0) {
        uint32_t en = read_u32_prop(svc, CFSTR("EldenHapticsEnabled"));
        uint32_t rst = read_u32_prop(svc, CFSTR("EldenHapticsResetMask"));
        uint32_t rdy = read_u32_prop(svc, CFSTR("EldenHapticsReadyMask"));
        uint32_t idL = read_u32_prop(svc, CFSTR("EldenHapticsLeftID"));
        uint32_t idR = read_u32_prop(svc, CFSTR("EldenHapticsRightID"));
        uint32_t pulses = read_u32_prop(svc, CFSTR("EldenHapticsPulses"));
        uint32_t errs = read_u32_prop(svc, CFSTR("EldenHapticsErrors"));
        printf("EldenHaptics: enabled=%u reset_mask=0x%x ready_mask=0x%x left_id=0x%04x right_id=0x%04x pulses=%u errors=%u\n",
               en, rst, rdy, idL, idR, pulses, errs);
        IOObjectRelease(svc);
        return (en && rdy == 3u) ? 0 : 1;
    }

    if (strcmp(argv[1], "pulse") == 0) {
        uint32_t wave = 1;
        uint32_t motor = 3;
        uint32_t gain = 0; // 0 -> preset/default

        int i = 2;
        if (i < argc && argv[i][0] != '-') {
            if (strcmp(argv[i], "light") == 0 || strcmp(argv[i], "1") == 0) wave = 1;
            else if (strcmp(argv[i], "medium") == 0 || strcmp(argv[i], "2") == 0) wave = 2;
            else if (strcmp(argv[i], "heavy") == 0 || strcmp(argv[i], "3") == 0) wave = 3;
            else {
                fprintf(stderr, "ERROR: unknown wave '%s'\n", argv[i]);
                IOObjectRelease(svc);
                return 2;
            }
            ++i;
        }
        for (; i < argc; ++i) {
            if (strcmp(argv[i], "--motor") == 0 && i + 1 < argc) {
                const char *m = argv[++i];
                if (strcmp(m, "left") == 0) motor = 1;
                else if (strcmp(m, "right") == 0) motor = 2;
                else if (strcmp(m, "both") == 0) motor = 3;
                else {
                    fprintf(stderr, "ERROR: unknown motor '%s'\n", m);
                    IOObjectRelease(svc);
                    return 2;
                }
            } else if (strcmp(argv[i], "--gain") == 0 && i + 1 < argc) {
                long g = strtol(argv[++i], NULL, 0);
                if (g < 1 || g > 0x60) {
                    fprintf(stderr, "ERROR: gain must be 1..96 (0x60 cap)\n");
                    IOObjectRelease(svc);
                    return 2;
                }
                gain = (uint32_t)g;
            } else {
                usage(argv[0]);
                IOObjectRelease(svc);
                return 2;
            }
        }

        uint32_t raw = (motor == 3 && gain == 0)
            ? wave
            : ((motor << 16) | ((gain ? gain : (wave == 1 ? 0x38u : wave == 2 ? 0x4cu : 0x60u)) << 8) | wave);

        CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &raw);
        kern_return_t kr = IORegistryEntrySetCFProperty(svc, CFSTR("elden-haptic-pulse"), num);
        CFRelease(num);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "ERROR: IORegistryEntrySetCFProperty failed: 0x%x\n", kr);
            IOObjectRelease(svc);
            return 1;
        }
        uint32_t pulses = read_u32_prop(svc, CFSTR("EldenHapticsPulses"));
        uint32_t errs = read_u32_prop(svc, CFSTR("EldenHapticsErrors"));
        printf("OK: pulse wave=%u motor=0x%x raw=0x%x (pulses=%u errors=%u)\n",
               wave, motor, raw, pulses, errs);
        IOObjectRelease(svc);
        return 0;
    }

    usage(argv[0]);
    IOObjectRelease(svc);
    return 2;
}
