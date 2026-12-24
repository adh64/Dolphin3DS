// Copyright 2016 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <memory>

namespace Config
{
class ConfigLayerLoader;
enum class LayerType;
struct Location;
}  // namespace Config

namespace ConfigLoaders
{
enum class WriteBackChangedValues
{
  No,
  Yes,
};

enum class SkipIfControlledByGuest
{
  No,
  Yes,
};

// Dolphin reads SYSCONF along with its own settings, except on the 3DS: the SD card takes long to
// answer, and nothing needs SYSCONF before a game starts. This has to be called before the first
// one does. (It also repairs SYSCONF if Dolphin crashed in a game the last time.)
void LoadSYSCONF();
void TransferSYSCONFControlToGuest();
void TransferSYSCONFControlFromGuest(WriteBackChangedValues write_back_changed_values);
void SaveToSYSCONF(Config::LayerType layer, SkipIfControlledByGuest skip,
                   std::function<bool(const Config::Location&)> predicate = {});
std::unique_ptr<Config::ConfigLayerLoader> GenerateBaseConfigLoader();
}  // namespace ConfigLoaders
