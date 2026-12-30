#pragma once
#include <windows.h>
#include <filesystem>

namespace fw {

std::filesystem::path DataDir();
void Log(const char* format, ...);

void InstallFileHooks();
void PreloadHotChunks();
void SaveFileStats();

bool InstallPsoHooks();
void PrewarmPipelines();

}