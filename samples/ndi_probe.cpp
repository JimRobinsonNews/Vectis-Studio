// Connects to an NDI source by name substring and reports what it receives.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <string>
#include <Processing.NDI.Lib.h>
int main(int argc, char** argv) {
    std::string want = argc > 1 ? argv[1] : "Vectis Studio Program";
    NDIlib_initialize();
    auto f = NDIlib_find_create_v2(nullptr);
    NDIlib_source_t src{}; bool found = false; std::string name;
    for (int i = 0; i < 10 && !found; i++) {
        NDIlib_find_wait_for_sources(f, 1000);
        uint32_t n = 0; auto* s = NDIlib_find_get_current_sources(f, &n);
        for (uint32_t k = 0; k < n; k++) if (std::string(s[k].p_ndi_name).find(want) != std::string::npos) { name = s[k].p_ndi_name; src.p_ndi_name = name.c_str(); found = true; }
    }
    if (!found) { std::printf("NOT FOUND: %s\n", want.c_str()); return 1; }
    std::printf("found: %s\n", name.c_str());
    NDIlib_recv_create_v3_t rc{}; rc.source_to_connect_to = src; rc.color_format = NDIlib_recv_color_format_BGRX_BGRA;
    auto rx = NDIlib_recv_create_v3(&rc);
    int vf = 0, af = 0, xr = 0, yr = 0; long samples = 0; float peak = 0;
    auto t0 = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3)) {
        NDIlib_video_frame_v2_t v{}; NDIlib_audio_frame_v3_t a{};
        auto t = NDIlib_recv_capture_v3(rx, &v, &a, nullptr, 200);
        if (t == NDIlib_frame_type_video) { vf++; xr = v.xres; yr = v.yres; NDIlib_recv_free_video_v2(rx, &v); }
        else if (t == NDIlib_frame_type_audio) { af++; samples += a.no_samples; const float* p = (const float*)a.p_data;
            for (int i = 0; i < a.no_samples; i++) peak = std::max(peak, std::abs(p[i])); NDIlib_recv_free_audio_v3(rx, &a); }
    }
    std::printf("video frames: %d (%dx%d)  audio frames: %d (%ld samples, peak %.3f)\n", vf, xr, yr, af, samples, peak);
    NDIlib_recv_destroy(rx); NDIlib_find_destroy(f); NDIlib_destroy();
}
