// SPDX-License-Identifier: MIT
#include "audio/AudioLayer.h"

#include "audio/EaAudioCoreFix.h"
#include "audio/GinsuAudioFix.h"
#include "audio/HeadphoneBinauralFix.h"
#include "audio/SoundDataManagerFix.h"

namespace ru::audio {

void InstallAudioCoreSubsystems() noexcept {
    InstallEaAudioCoreFix();
    InstallHeadphoneBinauralFix();
}

void InstallAudioDataSubsystem() noexcept {
    InstallSoundDataManagerFix();
}

void InstallAudioInterpolationSubsystem() noexcept {
    InstallGinsuAudioFix();
}

} // namespace ru::audio
