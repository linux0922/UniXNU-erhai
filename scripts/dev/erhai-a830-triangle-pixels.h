#pragma once
#include <stdint.h>

struct ErhaiTrianglePixels {
    unsigned foreground, blue, other;

    bool valid() const { return foreground >= 480 && foreground <= 544 && !other; }
};

// Vulkan readback is RGBA8. The retained GOP scanout uses BGRA8 words.
constexpr uint32_t erhaiTrianglePreviewPixel(uint32_t rgba)
{
    return (rgba & 0xff00ff00u) | ((rgba & 0xffu) << 16) | ((rgba >> 16) & 0xffu);
}

inline ErhaiTrianglePixels countErhaiTrianglePixels(const volatile uint32_t *pixels, bool green = false)
{
    ErhaiTrianglePixels result{};
    for (unsigned i = 0; i < 64 * 64; ++i) {
        const uint32_t pixel = pixels[i];
        const bool foreground = green ? pixel == 0xff00ff00u :
                                       pixel == 0xff007fffu || pixel == 0xff0080ffu;
        if (foreground)
            ++result.foreground;
        else if (pixel == 0xffff0000)
            ++result.blue;
        else
            ++result.other;
    }
    return result;
}
