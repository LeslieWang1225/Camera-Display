#include "aiq_manager.hpp"
#include "media_controller.hpp"

#include <uAPI2/rk_aiq_user_api2_ae.h>
#include <uAPI2/rk_aiq_user_api2_sysctl.h>

#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <system_error>

namespace {
void checkAiq(XCamReturn ret, const char* stage)
{
    if (ret != XCAM_RETURN_NO_ERROR)
        throw std::runtime_error(std::string("RKAIQ ") + stage + " failed: " + std::to_string(ret));
}

// 为 60 帧模式设置固定帧率，避免自动曝光改变出帧节奏。
void fixBin60(rk_aiq_sys_ctx_t* ctx)
{
    Uapi_ExpSwAttrV2_t ae{};
    ae.sync.sync_mode = RK_AIQ_UAPI_MODE_SYNC;
    checkAiq(rk_aiq_user_api2_ae_getExpSwAttr(ctx, &ae), "get AE");
    ae.sync.sync_mode = RK_AIQ_UAPI_MODE_ASYNC;
    ae.sync.done = false;
    ae.stAuto.stFrmRate.isFpsFix = true;
    ae.stAuto.stFrmRate.FpsValue = 60.f;
    checkAiq(rk_aiq_user_api2_ae_setExpSwAttr(ctx, ae), "set AE");
}
}

void AiqManager::checkExclusive()
{
    std::unique_ptr<DIR, int(*)(DIR*)> proc(opendir("/proc"), closedir);
    if (!proc) throw std::system_error(errno, std::generic_category(), "Open /proc");
    while (const auto* entry = readdir(proc.get())) {
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9') continue;
        std::ifstream file(std::string("/proc/") + entry->d_name + "/comm");
        std::string name;
        if (std::getline(file, name) && name == "rkaiq_3A_server")
            throw std::runtime_error("RKAIQ conflict: stop /etc/init.d/S40rkaiq_3A before camera_app");
    }
}

AiqManager::AiqManager(MediaController& media)
    : media_(media), statusPath_("/proc/" + media.nodes().driver), last_(std::chrono::steady_clock::now())
{
    checkExclusive();
    const auto& nodes = media.nodes();
    // 核对视频节点绑定的传感器与媒体拓扑一致。
    const char* bound = rk_aiq_uapi2_sysctl_getBindedSnsEntNmByVd(nodes.mainPath.c_str());
    if (!bound || nodes.sensorName != bound)
        throw std::runtime_error("RKAIQ sensor binding mismatch for " + nodes.mainPath);

    context_ = rk_aiq_uapi2_sysctl_init(nodes.sensorName.c_str(), "/etc/iqfiles/", nullptr, nullptr);
    if (!context_) throw std::runtime_error("RKAIQ init failed: check /etc/iqfiles/");
    mark("init");
    try {
        if (media.fps() == 60) fixBin60(context_);
        const auto& crop = media.outputCrop();
        checkAiq(rk_aiq_uapi2_sysctl_prepare(context_, crop.width, crop.height,
                                            RK_AIQ_WORKING_MODE_NORMAL), "prepare");
        mark("prepare");
        const auto ret = rk_aiq_uapi2_sysctl_start(context_);
        if (ret != XCAM_RETURN_NO_ERROR) {
            rk_aiq_uapi2_sysctl_stop(context_, false);
            checkAiq(ret, "start");
        }
        mark("start");
    } catch (...) {
        rk_aiq_uapi2_sysctl_deinit(context_);
        throw;
    }
}

AiqManager::~AiqManager()
{
    const auto ret = rk_aiq_uapi2_sysctl_stop(context_, false);
    if (ret != XCAM_RETURN_NO_ERROR)
        std::fprintf(stderr, "RKAIQ stop failed: %d\n", int(ret));
    rk_aiq_uapi2_sysctl_deinit(context_);
}

void AiqManager::mark(const char* stage)
{
    const auto now = std::chrono::steady_clock::now();
    if (std::getenv("COURSE_PROFILE"))
        std::printf("profile aiq_%s_ms=%.3f\n", stage,
                    std::chrono::duration<double, std::milli>(now - last_).count());
    last_ = now;
}

void AiqManager::streamStarted()
{
    mark("start_to_streamon");
}

// LSC、白平衡增益及原始域白平衡、曝光模块全部开启才视为就绪。
bool AiqManager::ready() const
{
    std::ifstream status(statusPath_);
    if (!status) throw std::runtime_error("Cannot read " + statusPath_);
    std::string line;
    unsigned mask = 0;
    while (std::getline(status, line)) {
        char key[32], state[32];
        if (std::sscanf(line.c_str(), "%31s %31s", key, state) != 2 ||
            std::string_view(state).substr(0, 3) != "ON(") continue;
        const std::string_view name(key);
        if (name == "LSC") mask |= 1;
        if (name == "AWBGAIN") mask |= 2;
        if (name == "RAWAWB") mask |= 4;
        if (name == "RAWAE0") mask |= 8;
    }
    return mask == 15;
}

void AiqManager::observeFrame()
{
    // 按实际出帧进度检查，不重启服务或重复开流。
    if (valid_ >= warmupFrames) return;
    if (++valid_ == 1) mark("first_frame");
    if (valid_ % 5) return;
    if (ready()) {
        std::printf("aiq ready frame=%u\n", valid_);
        mark("first_frame_to_ready");
        media_.confirm();
        valid_ = warmupFrames;
    } else if (valid_ == warmupFrames) {
        throw std::runtime_error("RKAIQ inactive after " + std::to_string(warmupFrames) +
                                 " frames: check " + statusPath_);
    }
}
