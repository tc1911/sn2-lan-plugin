#pragma once

#include <sn2/sn2.h>

#include <string>

namespace sn2lan {

class Tunnel;

// Installs the hooks through the loader's hook manager (the process has exactly
// one MinHook instance and it belongs to the loader).
bool hooksInstall(const Sn2Api* api, Tunnel* tunnel);
void hooksDetach();

void requestJoin(const std::string& target);
bool joinIssued();
std::string loginOptionsPreview();
std::string hookStatus();
bool hooksInstalled();

}  // namespace sn2lan
