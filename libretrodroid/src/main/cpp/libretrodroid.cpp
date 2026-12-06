/*
 *     Copyright (C) 2019  Filippo Scognamiglio
 *
 *     This program is free software: you can redistribute it and/or modify
 *     it under the terms of the GNU General Public License as published by
 *     the Free Software Foundation, either version 3 of the License, or
 *     (at your option) any later version.
 *
 *     This program is distributed in the hope that it will be useful,
 *     but WITHOUT ANY WARRANTY; without even the implied warranty of
 *     MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *     GNU General Public License for more details.
 *
 *     You should have received a copy of the GNU General Public License
 *     along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include <signal.h>

namespace {
// Vita installs a SIGSEGV handler but does not unregister it on deinit.
// Restore the host handler before the handler code is unmapped.
struct sigaction vitaHostSegv{};
bool restoreVitaSegv = false;
}

#include <jni.h>

#include <EGL/egl.h>

#include <string>
#include <cmath>
#include <utility>
#include <vector>
#include <unordered_set>

#include "libretrodroid.h"
#include "achievements.h"
#include "utils/libretrodroidexception.h"
#include "log.h"
#include "core.h"
#include "audio.h"
#include "video.h"
#include "renderers/renderer.h"
#include "fpssync.h"
#include "input.h"
#include "rumble.h"
#include "shadermanager.h"
#include "utils/javautils.h"
#include "environment.h"
#include "vulkanbridge.h"
#include "renderers/es3/framebufferrenderer.h"
#include "renderers/es2/imagerendereres2.h"
#include "renderers/es3/imagerendereres3.h"
#include "utils/utils.h"
#include "utils/rect.h"
#include "errorcodes.h"
#include "vfs/vfs.h"

namespace libretrodroid {

uintptr_t LibretroDroid::callback_get_current_framebuffer() {
    return LibretroDroid::getInstance().handleGetCurrentFrameBuffer();
}

void LibretroDroid::callback_hw_video_refresh(
    const void *data,
    unsigned width,
    unsigned height,
    size_t pitch
) {
    LOGD("hw video refresh callback called %i %i", width, height);
    if (VulkanBridge::get().requested) {
        data = VulkanBridge::get().readFrame(width, height, data == nullptr);
        pitch = width * 4;
    }
    LibretroDroid::getInstance().handleVideoRefresh(data, width, height, pitch);
}

void LibretroDroid::callback_audio_sample(int16_t left, int16_t right) {
    LOGE("callback audio sample (left, right) has been called");
}

size_t LibretroDroid::callback_set_audio_sample_batch(const int16_t *data, size_t frames) {
    return LibretroDroid::getInstance().handleAudioCallback(data, frames);
}

void LibretroDroid::callback_retro_set_input_poll() {
    // Do nothing in here...
}

int16_t LibretroDroid::callback_set_input_state(
    unsigned int port,
    unsigned int device,
    unsigned int index,
    unsigned int id
) {
    return LibretroDroid::getInstance().handleSetInputState(port, device, index, id);
}

void LibretroDroid::updateAudioSampleRateMultiplier() {
    if (audio) {
        audio->setPlaybackSpeed(frameSpeed);
    }
}

// TODO... Do we really need this?
void LibretroDroid::resetGlobalVariables() {
    rewindCaptureEnabled = false; rewindHardware = false; rewindVideoFrames = rewindFrameCredit = 0;
    rewindPbo = rewindFbo = rewindTexture = 0; rewindFence = nullptr; rewindPendingState.clear();
    rewindFrame.clear(); rewindWidth = rewindHeight = 0;
    core = nullptr;
    audio = nullptr;
    video = nullptr;
    fpsSync = nullptr;
    input = nullptr;
    rumble = nullptr;
}

int LibretroDroid::availableDisks() {
    return Environment::getInstance().getRetroDiskControlCallback() != nullptr
           ? Environment::getInstance().getRetroDiskControlCallback()->get_num_images()
           : 0;
}

int LibretroDroid::currentDisk() {
    return Environment::getInstance().getRetroDiskControlCallback() != nullptr
           ? Environment::getInstance().getRetroDiskControlCallback()->get_image_index()
           : 0;
}

void LibretroDroid::changeDisk(unsigned int index) {
    if (Environment::getInstance().getRetroDiskControlCallback() == nullptr) {
        LOGE("Cannot swap disk. This platform does not support it.");
        return;
    }

    if (index < 0 || index >= Environment::getInstance().getRetroDiskControlCallback()->get_num_images()) {
        LOGE("Requested image index is not valid.");
        return;
    }

    if (Environment::getInstance().getRetroDiskControlCallback()->get_image_index() != index) {
        Environment::getInstance().getRetroDiskControlCallback()->set_eject_state(true);
        Environment::getInstance().getRetroDiskControlCallback()->set_image_index((unsigned) index);
        Environment::getInstance().getRetroDiskControlCallback()->set_eject_state(false);
    }
}

void LibretroDroid::updateVariable(const Variable& variable) {
    Environment::getInstance().updateVariable(variable.key, variable.value);
}

std::vector<Variable> LibretroDroid::getVariables() {
    return Environment::getInstance().getVariables();
}

std::vector<std::vector<struct Controller>> LibretroDroid::getControllers() {
    return Environment::getInstance().getControllers();
}

void LibretroDroid::setControllerType(unsigned int port, unsigned int type) {
    core->retro_set_controller_port_device(port, type);
}

bool LibretroDroid::unserializeState(int8_t *data, size_t size) {
    std::lock_guard<std::mutex> lock(coreLock);
    rewindFrameCredit = 0;

    return core->retro_unserialize(data, size);
}

JNIEXPORT jboolean JNICALL LibretroDroid::unserializeSRAM(int8_t* data, size_t size) {
    std::lock_guard<std::mutex> lock(coreLock);

    size_t sramSize = core->retro_get_memory_size(RETRO_MEMORY_SAVE_RAM);
    void *sramState = core->retro_get_memory_data(RETRO_MEMORY_SAVE_RAM);

    if (sramState == nullptr) {
        LOGE("Cannot load SRAM: nullptr in retro_get_memory_data");
        return false;
    }

    if (size > sramSize) {
        LOGE("Cannot load SRAM: size mismatch");
        return false;
    }

    memcpy(sramState, data, size);

    return true;
}

std::pair<void*, size_t> LibretroDroid::getMemoryRegion(unsigned id) {
    std::lock_guard<std::mutex> lock(coreLock);

    if (core == nullptr) {
        return std::pair<void*, size_t>(nullptr, 0);
    }

    size_t size = core->retro_get_memory_size(id);
    void* data = core->retro_get_memory_data(id);

    // A core with nothing mapped for this id answers null, a zero size, or both.
    // Not an error: plenty of cores expose no save RAM at all.
    if (data == nullptr || size == 0) {
        return std::pair<void*, size_t>(nullptr, 0);
    }

    return std::pair<void*, size_t>(data, size);
}

const std::vector<struct MemoryDescriptor> &LibretroDroid::getMemoryMap() {
    return Environment::getInstance().getMemoryMap();
}

std::pair<int8_t*, size_t> LibretroDroid::serializeSRAM() {
    std::lock_guard<std::mutex> lock(coreLock);

    size_t size = core->retro_get_memory_size(RETRO_MEMORY_SAVE_RAM);
    auto* data = new int8_t[size];
    memcpy(data, (int8_t*) core->retro_get_memory_data(RETRO_MEMORY_SAVE_RAM), size);

    return std::pair(data, size);
}

void LibretroDroid::onSurfaceChanged(unsigned int width, unsigned int height) {
    LOGD("Performing libretrodroid onSurfaceChanged");
    if (video) video->updateScreenSize(width, height);
}

void LibretroDroid::onSurfaceCreated() {
    LOGD("Performing libretrodroid onSurfaceCreated");
    // Previous handles belong to the old EGL context, which Android destroyed.
    rewindPbo = rewindFbo = rewindTexture = 0; rewindFence = nullptr; rewindPendingState.clear();
    VulkanBridge::get().initialize();

    struct retro_system_av_info system_av_info {};
    core->retro_get_system_av_info(&system_av_info);

    video = nullptr;

    Video::RenderingOptions renderingOptions {
        Environment::getInstance().isUseHwAcceleration(),
        system_av_info.geometry.base_width,
        system_av_info.geometry.base_height,
        Environment::getInstance().isUseDepth(),
        Environment::getInstance().isUseStencil(),
        openglESVersion,
        Environment::getInstance().getPixelFormat()
    };

    auto newVideo = new Video(
        renderingOptions,
        fragmentShaderConfig,
        Environment::getInstance().isBottomLeftOrigin(),
        Environment::getInstance().getScreenRotation(),
        skipDuplicateFrames,
        immersiveModeEnabled,
        viewportRect,
        immersiveModeConfig,
        viewportAlignment
    );

    video = std::unique_ptr<Video>(newVideo);

    if (Environment::getInstance().getHwContextReset() != nullptr) {
        Environment::getInstance().getHwContextReset()();
    }
}

void LibretroDroid::onMotionEvent(
    unsigned int port,
    unsigned int source,
    float xAxis,
    float yAxis
) {
    LOGD("Received motion event: %d %.2f, %.2f", source, xAxis, yAxis);
    if (input) {
        input->onMotionEvent(port, source, xAxis, yAxis);
    }
}

void LibretroDroid::onTouchEvent(float xAxis, float yAxis) {
    LOGD("Received touch event: %.2f, %.2f", xAxis, yAxis);
    if (input && video) {
        auto [x, y] = video->getLayout().getRelativePosition(xAxis, yAxis);
        input->onMotionEvent(0, Input::MOTION_SOURCE_POINTER, x, y);
    }
}

void LibretroDroid::onKeyEvent(unsigned int port, int action, int keyCode) {
    LOGD("Received key event with action (%d) and keycode (%d)", action, keyCode);
    if (input) {
        input->onKeyEvent(port, action, keyCode);
    }
}

void LibretroDroid::create(
    unsigned int GLESVersion,
    const std::string& soFilePath,
    const std::string& systemDir,
    const std::string& savesDir,
    std::vector<Variable> variables,
    const ShaderManager::Config& shaderConfig,
    float refreshRate,
    bool lowLatencyAudio,
    bool enableVirtualFileSystem,
    bool enableMicrophone,
    bool duplicateFrames,
    std::optional<ImmersiveMode::Config> immersiveModeConfig,
    const std::string& language
) {
    LOGD("Performing libretrodroid create");

    resetGlobalVariables();

    Environment::getInstance().initialize(systemDir, savesDir, &callback_get_current_framebuffer);
    Environment::getInstance().setLanguage(language);
    Environment::getInstance().setEnableVirtualFileSystem(enableVirtualFileSystem);
    Environment::getInstance().setEnableMicrophone(enableMicrophone);

    openglESVersion = GLESVersion;
    screenRefreshRate = refreshRate;
    skipDuplicateFrames = duplicateFrames;
    immersiveModeEnabled = GLESVersion >= 3 && immersiveModeConfig.has_value();
    this->immersiveModeConfig = immersiveModeConfig.value_or(ImmersiveMode::Config{});
    audioEnabled = true;
    frameSpeed = 1;

    core = std::make_unique<Core>(soFilePath);

    core->retro_set_video_refresh(&callback_hw_video_refresh);
    core->retro_set_environment(&Environment::callback_environment);
    core->retro_set_audio_sample(&callback_audio_sample);
    core->retro_set_audio_sample_batch(&callback_set_audio_sample_batch);
    core->retro_set_input_poll(&callback_retro_set_input_poll);
    core->retro_set_input_state(&callback_set_input_state);

    std::for_each(variables.begin(), variables.end(), [&](const Variable& v) {
        updateVariable(v);
    });

    retro_system_info signalInfo{};
    core->retro_get_system_info(&signalInfo);
    restoreVitaSegv = signalInfo.library_name && std::string(signalInfo.library_name) == "Vita3K" &&
        sigaction(SIGSEGV, nullptr, &vitaHostSegv) == 0;
    core->retro_init();

    preferLowLatencyAudio = lowLatencyAudio;

    // HW accelerated cores are only supported on opengles 3.
    if (Environment::getInstance().isUseHwAcceleration() && openglESVersion < 3) {
        throw LibretroDroidError("OpenGL ES 3 is required for this Core", ERROR_GL_NOT_COMPATIBLE);
    }

    fragmentShaderConfig = shaderConfig;

    rumble = std::make_unique<Rumble>();
}

void LibretroDroid::loadGameFromPath(const std::string& gamePath) {
    LOGD("Performing libretrodroid loadGameFromPath");
    struct retro_system_info system_info {};
    core->retro_get_system_info(&system_info);

    struct retro_game_info game_info {};
    game_info.path = Utils::cloneToCString(gamePath);
    game_info.meta = nullptr;

    if (system_info.need_fullpath) {
        game_info.data = nullptr;
        game_info.size = 0;
    } else {
        struct Utils::ReadResult file = Utils::readFileAsBytes(gamePath);
        game_info.data = file.data;
        game_info.size = file.size;
    }

    bool result = core->retro_load_game(&game_info);
    if (!result) {
        LOGE("Cannot load game. Leaving.");
        throw std::runtime_error("Cannot load game");
    }

    afterGameLoad();
}

void LibretroDroid::loadGameFromBytes(const int8_t *data, size_t size) {
    LOGD("Performing libretrodroid loadGameFromBytes");

    struct retro_system_info system_info {};
    core->retro_get_system_info(&system_info);

    struct retro_game_info game_info {};
    game_info.path = nullptr;
    game_info.meta = nullptr;

    if (system_info.need_fullpath) {
        game_info.data = nullptr;
        game_info.size = 0;
    } else {
        game_info.data = data;
        game_info.size = size;
    }

    bool result = core->retro_load_game(&game_info);
    if (!result) {
        LOGE("Cannot load game. Leaving.");
        throw std::runtime_error("Cannot load game");
    }

    afterGameLoad();
}

void LibretroDroid::loadGameFromVirtualFiles(std::vector<VFSFile> virtualFiles) {
    LOGD("Performing libretrodroid loadGameFromVirtualFiles");
    struct retro_system_info system_info {};
    core->retro_get_system_info(&system_info);

    if (virtualFiles.empty()) {
        LOGE("Calling loadGameFromVirtualFiles without any file.");
        throw std::runtime_error("Calling loadGameFromVirtualFiles without any file.");
    }

    std::string firstFilePath = virtualFiles[0].getFileName();
    int firstFileFD = virtualFiles[0].getFD();

    bool loadUsingVFS = system_info.need_fullpath || virtualFiles.size() > 1;

    struct retro_game_info game_info {};
    game_info.path = Utils::cloneToCString(firstFilePath);
    game_info.meta = nullptr;

    if (loadUsingVFS) {
        VFS::getInstance().initialize(std::move(virtualFiles));
    }

    if (loadUsingVFS) {
        game_info.data = nullptr;
        game_info.size = 0;
    } else {
        struct Utils::ReadResult file = Utils::readFileAsBytes(firstFileFD);
        game_info.data = file.data;
        game_info.size = file.size;
    }

    bool result = core->retro_load_game(&game_info);
    if (!result) {
        LOGE("Cannot load game. Leaving.");
        throw std::runtime_error("Cannot load game");
    }

    afterGameLoad();
}

void LibretroDroid::destroy() {
    std::lock_guard<std::mutex> lock(coreLock);

    LOGD("Performing libretrodroid destroy");

    // ARMSX2 releases its GS-thread context in context_destroy, so its worker
    // must stop first. Other cores retain their existing order: PPSSPP deletes
    // its graphics-context object in unload_game and its destroy callback
    // would dereference that deleted object if called afterwards.
    retro_system_info info{};
    core->retro_get_system_info(&info);
    // PPSSPP installs its fault handler on the emulation thread, but unload
    // restores that thread's saved alternate signal stack on our caller (the
    // Android UI thread). Preserve the UI thread's own stack across cleanup.
    stack_t callerSignalStack{};
    const bool restoreSignalStack = info.library_name &&
        std::string(info.library_name) == "PPSSPP" &&
        sigaltstack(nullptr, &callerSignalStack) == 0;
    const bool unloadFirst = info.library_name && std::string(info.library_name) == "ARMSX2";
    if (unloadFirst) core->retro_unload_game();

    if (Environment::getInstance().getHwContextDestroy() != nullptr) {
        Environment::getInstance().getHwContextDestroy()();
    }

    if (!unloadFirst) core->retro_unload_game();
    core->retro_deinit();
    if (restoreSignalStack) sigaltstack(&callerSignalStack, nullptr);

    video = nullptr;
    VulkanBridge::get().destroy();
    if (restoreVitaSegv) {
        sigaction(SIGSEGV, &vitaHostSegv, nullptr);
        restoreVitaSegv = false;
    }
    core = nullptr;
    rumble = nullptr;
    fpsSync = nullptr;
    audio = nullptr;

    Environment::getInstance().deinitialize();
    VFS::getInstance().deinitialize();
}

void LibretroDroid::resume() {
    LOGD("Performing libretrodroid resume");

    input = std::make_unique<Input>();

    fpsSync->reset();
    audio->start();
    refreshAspectRatio();
}

void LibretroDroid::pause() {
    LOGD("Performing libretrodroid pause");
    audio->stop();

    input = nullptr;
}

void LibretroDroid::step() {
    std::lock_guard<std::mutex> lock(coreLock);

    LOGD("Stepping into retro_run()");

    unsigned frames = 1;
    if (fpsSync) {
        unsigned requestedFrames = fpsSync->advanceFrames();

        // If the application runs too slow it's better to just skip those frames.
        frames = std::min(requestedFrames, 2u);
    }

    for (size_t i = 0; i < frames * frameSpeed; i++) {
        // Some cores (Mupen64Plus) yield a frame while serializing. That frame
        // already belongs to this display tick; do not advance the game twice.
        if (rewindFrameCredit) --rewindFrameCredit;
        else core->retro_run();
        // Between frames, not during one: a value read mid-frame may be torn, and
        // rcheevos assumes it is looking at a settled frame. Inside the loop
        // rather than after it so a run that advanced two frames is evaluated
        // twice -- an achievement with a hit count would otherwise miss one.
        Achievements::getInstance().doFrame();
    }

    if (video && !video->rendersInVideoCallback()) {
        video->renderFrame();
    }

    if (fpsSync) {
        fpsSync->wait();
    }

    if (rumble && rumbleEnabled) {
        rumble->fetchFromEnvironment();
    }

    // Some games override the core geometry at runtime. These fields get updated in retro_run().
    if (video && Environment::getInstance().isGameGeometryUpdated()) {
        Environment::getInstance().clearGameGeometryUpdated();

        video->updateRendererSize(
            Environment::getInstance().getGameGeometryWidth(),
            Environment::getInstance().getGameGeometryHeight()
        );

        dirtyVideo = true;
    }

    if (video && Environment::getInstance().isScreenRotationUpdated()) {
        Environment::getInstance().clearScreenRotationUpdated();

        video->updateRotation(Environment::getInstance().getScreenRotation());
    }
}

float LibretroDroid::getAspectRatio() {
    float gameAspectRatio = Environment::getInstance().retrieveGameSpecificAspectRatio();
    return gameAspectRatio > 0 ? gameAspectRatio : defaultAspectRatio;
}

void LibretroDroid::refreshAspectRatio() {
    video->updateAspectRatio(getAspectRatio());
}

void LibretroDroid::setRumbleEnabled(bool enabled) {
    rumbleEnabled = enabled;
}

bool LibretroDroid::isRumbleEnabled() const {
    return rumbleEnabled;
}

void LibretroDroid::setFrameSpeed(unsigned int speed) {
    frameSpeed = speed;
    updateAudioSampleRateMultiplier();
}

void LibretroDroid::setAudioEnabled(bool enabled) {
    audioEnabled = enabled;
}

void LibretroDroid::setShaderConfig(ShaderManager::Config shaderConfig) {
    fragmentShaderConfig = std::move(shaderConfig);
    if (video) {
        video->updateShaderType(fragmentShaderConfig);
    }
}

void LibretroDroid::handleVideoRefresh(
    const void *data,
    unsigned int width,
    unsigned int height,
    size_t pitch
) {
    ++rewindVideoFrames;
    // Only software cores explicitly opting into rewind pay this bounded memcpy.
    // Copy before the renderer can convert/mutate a 0RGB1555 source in place.
    // Null means a duplicate frame; keep the preceding image in that case.
    if (rewindCaptureEnabled && data) {
        rewindHardware = data == RETRO_HW_FRAME_BUFFER_VALID;
        const int format = Environment::getInstance().getPixelFormat();
        const size_t row = static_cast<size_t>(width) * (format == RETRO_PIXEL_FORMAT_XRGB8888 ? 4 : 2);
        if (data != RETRO_HW_FRAME_BUFFER_VALID && width && height && width <= 4096 && height <= 4096 &&
            row <= pitch && row * height <= 8 * 1024 * 1024) {
            rewindFrame.resize(row * height);
            for (unsigned y = 0; y < height; ++y)
                memcpy(rewindFrame.data() + y * row, static_cast<const uint8_t*>(data) + y * pitch, row);
            rewindWidth = width; rewindHeight = height; rewindPixelFormat = format;
        } else {
            rewindFrame.clear();
            rewindWidth = rewindHardware ? width : 0; rewindHeight = rewindHardware ? height : 0;
        }
    }
    if (video) {
        video->onNewFrame(data, width, height, pitch);

        if (video->rendersInVideoCallback()) {
            video->renderFrame();
        }
    }
}

size_t LibretroDroid::handleAudioCallback(const int16_t *data, size_t frames) {
    if (audio && audioEnabled) {
        audio->write(data, frames);
    }
    return frames;
}

int16_t LibretroDroid::handleSetInputState(
    unsigned int port,
    unsigned int device,
    unsigned int index,
    unsigned int id
) {
    if (input) {
        return input->getInputState(port, device, index, id);
    }
    return 0;
}

uintptr_t LibretroDroid::handleGetCurrentFrameBuffer() {
    if (video) {
        return video->getCurrentFramebuffer();
    }
    return 0;
}

void LibretroDroid::reset() {
    std::lock_guard<std::mutex> lock(coreLock);
    rewindFrameCredit = 0;
    clearRewindReadback();

    core->retro_reset();
}

std::pair<int8_t*, size_t> LibretroDroid::serializeState() {
    std::lock_guard<std::mutex> lock(coreLock);

    size_t size = core->retro_serialize_size();
    auto data = new int8_t[size];

    core->retro_serialize(data, size);

    return std::pair(data, size);
}

void LibretroDroid::setRewindCaptureEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(coreLock);
    rewindCaptureEnabled = enabled;
    if (!enabled) { clearRewindReadback(); rewindFrame.clear(); rewindWidth = rewindHeight = 0; rewindHardware = false; }
}

void LibretroDroid::cancelRewindCapture() {
    std::lock_guard<std::mutex> lock(coreLock);
    clearRewindReadback();
}

void LibretroDroid::clearRewindReadback() {
    if (rewindFence) glDeleteSync(rewindFence);
    if (rewindPbo) glDeleteBuffers(1, &rewindPbo);
    if (rewindFbo) glDeleteFramebuffers(1, &rewindFbo);
    if (rewindTexture) glDeleteTextures(1, &rewindTexture);
    rewindFence = nullptr; rewindPbo = rewindFbo = rewindTexture = 0;
    rewindPendingState.clear();
}

// Match the core's counter-clockwise quarter turns for vertical arcade games.
static void rotateRewindImage(std::vector<uint8_t>& image) {
    if (image.size() < 8) return;
    const int turns = (static_cast<int>(std::lround(-Environment::getInstance().getScreenRotation() / (M_PI / 2.0))) % 4 + 4) % 4;
    unsigned w = 0, h = 0;
    for (unsigned b=0; b<4; ++b) { w |= unsigned(image[b]) << (8*b); h |= unsigned(image[4+b]) << (8*b); }
    for (int turn=0; turn<turns; ++turn) {
        std::vector<uint8_t> rotated(image.size());
        for (unsigned b=0; b<4; ++b) { rotated[b]=h >> (8*b); rotated[4+b]=w >> (8*b); }
        for (unsigned y=0; y<h; ++y) for (unsigned x=0; x<w; ++x)
            memcpy(rotated.data()+8+((w-1-x)*h+y)*4, image.data()+8+(y*w+x)*4, 4);
        image=std::move(rotated); std::swap(w,h);
    }
}

// Called between frames. Hardware images use a small PBO and a zero-timeout
// fence poll: never wait for the GPU or hold gameplay across an async callback.
// An empty state with a nonempty image signals a pending readback to JNI.
std::pair<std::vector<uint8_t>, std::vector<uint8_t>> LibretroDroid::captureRewindState() {
    std::lock_guard<std::mutex> lock(coreLock);
    if (!core || !rewindCaptureEnabled) return {};
    if (rewindFence) {
        GLenum status = glClientWaitSync(rewindFence, 0, 0);
        if (status == GL_TIMEOUT_EXPIRED) return {{}, {0}};
        if (status == GL_WAIT_FAILED) { clearRewindReadback(); return {}; }
        const unsigned w = rewindPendingWidth, h = rewindPendingHeight;
        GLint previous; glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &previous);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, rewindPbo);
        const auto* rgba = static_cast<const uint8_t*>(glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, w*h*4, GL_MAP_READ_BIT));
        std::vector<uint8_t> image;
        if (rgba) {
            image.resize(8 + w*h*4);
            for (unsigned byte=0; byte<4; ++byte) { image[byte] = w >> (8*byte); image[4+byte] = h >> (8*byte); }
            const bool flip = Environment::getInstance().isBottomLeftOrigin();
            for (unsigned y=0; y<h; ++y) for (unsigned x=0; x<w; ++x) {
                const size_t from = ((flip ? h-1-y : y)*w+x)*4, to = 8+(y*w+x)*4;
                image[to]=rgba[from+2]; image[to+1]=rgba[from+1]; image[to+2]=rgba[from]; image[to+3]=255;
            }
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, previous);
        rotateRewindImage(image);
        auto state = std::move(rewindPendingState);
        clearRewindReadback();
        return image.empty() ? std::pair<std::vector<uint8_t>,std::vector<uint8_t>>{} : std::make_pair(std::move(state),std::move(image));
    }
    if (!rewindWidth || !rewindHeight || (!rewindHardware && rewindFrame.empty())) return {};
    const size_t size = core->retro_serialize_size();
    if (!size || size > 64 * 1024 * 1024) return {};
    const float reportedAspect = getAspectRatio();
    const float aspect = reportedAspect > 0.05f && reportedAspect < 20.0f
        ? reportedAspect : static_cast<float>(rewindWidth) / rewindHeight;
    // Preserve native detail (including pixel-aspect correction), bounded for
    // the large rewind preview. Never enlarge small frames just to fill 512px.
    const unsigned edge = static_cast<unsigned>(std::min(512.0f, std::ceil(aspect >= 1
        ? std::max(static_cast<float>(rewindWidth), rewindHeight * aspect)
        : std::max(static_cast<float>(rewindHeight), rewindWidth / aspect))));
    const unsigned w = aspect >= 1 ? edge : std::max(1u, static_cast<unsigned>(edge * aspect));
    const unsigned h = aspect >= 1 ? std::max(1u, static_cast<unsigned>(edge / aspect)) : edge;
    std::vector<uint8_t> state(size);
    const auto before = rewindVideoFrames;
    const bool saved = core->retro_serialize(state.data(), size);
    // Mupen advances its coroutine to the next VI for a save job, bypassing
    // retro_run's video callback on that path.
    retro_system_info info{}; core->retro_get_system_info(&info);
    auto advanced = rewindVideoFrames - before;
    if (saved && info.library_name && std::string(info.library_name) == "Mupen64Plus-Next")
        advanced = std::max<uint64_t>(advanced, 1);
    rewindFrameCredit += advanced;
    if (!saved) return {};
    if (rewindHardware) {
        if (openglESVersion < 3 || !video) return {};
        GLint read, draw, texture, pack, packAlignment, rowLength, skipRows, skipPixels;
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&read); glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&draw);
        glGetIntegerv(GL_TEXTURE_BINDING_2D,&texture); glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING,&pack);
        glGetIntegerv(GL_PACK_ALIGNMENT,&packAlignment); glGetIntegerv(GL_PACK_ROW_LENGTH,&rowLength);
        glGetIntegerv(GL_PACK_SKIP_ROWS,&skipRows); glGetIntegerv(GL_PACK_SKIP_PIXELS,&skipPixels);
        glGenTextures(1,&rewindTexture); glBindTexture(GL_TEXTURE_2D,rewindTexture);
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,w,h,0,GL_RGBA,GL_UNSIGNED_BYTE,nullptr);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST); glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
        glGenFramebuffers(1,&rewindFbo); glBindFramebuffer(GL_DRAW_FRAMEBUFFER,rewindFbo);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,rewindTexture,0);
        glBindFramebuffer(GL_READ_FRAMEBUFFER,video->getCurrentFramebuffer());
        const bool scissor = glIsEnabled(GL_SCISSOR_TEST); glDisable(GL_SCISSOR_TEST);
        glBlitFramebuffer(0,0,rewindWidth,rewindHeight,0,0,w,h,GL_COLOR_BUFFER_BIT,GL_NEAREST);
        if (scissor) glEnable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_READ_FRAMEBUFFER,rewindFbo);
        glGenBuffers(1,&rewindPbo); glBindBuffer(GL_PIXEL_PACK_BUFFER,rewindPbo);
        glBufferData(GL_PIXEL_PACK_BUFFER,w*h*4,nullptr,GL_STREAM_READ);
        glPixelStorei(GL_PACK_ALIGNMENT,1); glPixelStorei(GL_PACK_ROW_LENGTH,0);
        glPixelStorei(GL_PACK_SKIP_ROWS,0); glPixelStorei(GL_PACK_SKIP_PIXELS,0);
        glReadPixels(0,0,w,h,GL_RGBA,GL_UNSIGNED_BYTE,nullptr);
        rewindFence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0); glFlush();
        glPixelStorei(GL_PACK_ALIGNMENT,packAlignment); glPixelStorei(GL_PACK_ROW_LENGTH,rowLength);
        glPixelStorei(GL_PACK_SKIP_ROWS,skipRows); glPixelStorei(GL_PACK_SKIP_PIXELS,skipPixels);
        glBindBuffer(GL_PIXEL_PACK_BUFFER,pack); glBindTexture(GL_TEXTURE_2D,texture);
        glBindFramebuffer(GL_READ_FRAMEBUFFER,read); glBindFramebuffer(GL_DRAW_FRAMEBUFFER,draw);
        if (!rewindFence) { clearRewindReadback(); return {}; }
        rewindPendingWidth=w; rewindPendingHeight=h; rewindPendingState=std::move(state);
        return {{}, {0}};
    }
    // Little-endian width, height, followed by Android ARGB color integers.
    std::vector<uint8_t> image(8 + w * h * 4);
    auto put = [&](size_t offset, uint32_t value) {
        for (unsigned byte = 0; byte < 4; ++byte) image[offset + byte] = value >> (8 * byte);
    };
    put(0, w); put(4, h);
    for (unsigned y = 0; y < h; ++y) for (unsigned x = 0; x < w; ++x) {
        const size_t index = static_cast<size_t>(y * rewindHeight / h) * rewindWidth + x * rewindWidth / w;
        uint32_t color;
        if (rewindPixelFormat == RETRO_PIXEL_FORMAT_XRGB8888) {
            memcpy(&color, rewindFrame.data() + index * 4, 4);
            color |= 0xff000000u;
        } else {
            uint16_t pixel; memcpy(&pixel, rewindFrame.data() + index * 2, 2);
            const bool rgb565 = rewindPixelFormat == RETRO_PIXEL_FORMAT_RGB565;
            const unsigned red = (pixel >> (rgb565 ? 11 : 10)) & 31;
            const unsigned green = (pixel >> 5) & (rgb565 ? 63 : 31);
            const unsigned blue = pixel & 31;
            color = 0xff000000u | ((red * 255 / 31) << 16) |
                ((green * 255 / (rgb565 ? 63 : 31)) << 8) | (blue * 255 / 31);
        }
        put(8 + (y * w + x) * 4, color);
    }
    rotateRewindImage(image);
    return {std::move(state), std::move(image)};
}

void LibretroDroid::resetCheat() {
    std::lock_guard<std::mutex> lock(coreLock);

    core->retro_cheat_reset();
}

void LibretroDroid::setCheat(unsigned index, bool enabled, const std::string& code) {
    std::lock_guard<std::mutex> lock(coreLock);

    core->retro_cheat_set(index, enabled, Utils::cloneToCString(code));
}

bool LibretroDroid::requiresVideoRefresh() const {
    return dirtyVideo;
}

void LibretroDroid::clearRequiresVideoRefresh() {
    dirtyVideo = false;
}

void LibretroDroid::afterGameLoad() {
    struct retro_system_av_info system_av_info {};
    core->retro_get_system_av_info(&system_av_info);

    fpsSync = std::make_unique<FPSSync>(system_av_info.timing.fps, screenRefreshRate);

    double inputSampleRate = system_av_info.timing.sample_rate * fpsSync->getTimeStretchFactor();

    audio = std::make_unique<Audio>(
        (int32_t) std::lround(inputSampleRate),
        system_av_info.timing.fps,
        preferLowLatencyAudio
    );

    updateAudioSampleRateMultiplier();

    defaultAspectRatio = findDefaultAspectRatio(system_av_info);
}

float LibretroDroid::findDefaultAspectRatio(const retro_system_av_info& system_av_info) {
    float result = system_av_info.geometry.aspect_ratio;
    if (result < 0) {
        result =
            (float) system_av_info.geometry.base_width / (float) system_av_info.geometry.base_height;
    }
    return result;
}

void LibretroDroid::handleRumbleUpdates(const std::function<void(int, float, float)> &handler) {
    if (rumble && rumbleEnabled) {
        rumble->handleRumbleUpdates(handler);
    }
}

void LibretroDroid::setViewport(Rect viewportRect) {
    this->viewportRect = viewportRect;

    if (video != nullptr) {
        video->updateViewportSize(viewportRect);
    }
}

void LibretroDroid::setViewportAlignment(unsigned int viewportAlignment) {
    this-> viewportAlignment = viewportAlignment;

    if (video) {
        this->video->updateViewportAlignment(viewportAlignment);
    }
}

} //namespace libretrodroid
