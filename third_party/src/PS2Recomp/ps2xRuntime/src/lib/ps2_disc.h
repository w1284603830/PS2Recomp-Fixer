#pragma once

#include "ps2x/iop/ps2_disc_image.h"

// Generation changes on media or loose-root replacement so EE file registrations can expire together.
std::shared_ptr<ps2x::iop::Ps2DiscImage> ps2GetSharedDiscImage(uint64_t *generation = nullptr);
void ps2ResetSharedDiscImage();
void ps2ChangeCdImage(const std::filesystem::path &image);
