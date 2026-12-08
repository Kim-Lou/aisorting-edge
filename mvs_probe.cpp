#include <MvCameraControl.h>
#include <cstdio>

int main() {
#ifdef MVS_INIT
    if (MV_CC_Initialize() != MV_OK) return 1;
#endif
    MV_CC_DEVICE_INFO_LIST devices{};
    const int result = MV_CC_EnumDevices(MV_GIGE_DEVICE, &devices);
    if (result != MV_OK) std::printf("MVS 枚举失败 0x%08x", static_cast<unsigned>(result));
    if (result == MV_OK && !devices.nDeviceNum) std::puts("未发现 GigE 相机");
    if (result == MV_OK) {
        for (unsigned i = 0; i < devices.nDeviceNum; ++i) {
            const auto &camera = devices.pDeviceInfo[i]->SpecialInfo.stGigEInfo;
            const auto ip = camera.nCurrentIp;
            std::printf("%.32s  SN %.16s  %u.%u.%u.%u\n", camera.chModelName,
                        camera.chSerialNumber, ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
        }
    }
#ifdef MVS_INIT
    MV_CC_Finalize();
#endif
    return result == MV_OK ? 0 : 1;
}
