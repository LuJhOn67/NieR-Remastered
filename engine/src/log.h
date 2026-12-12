#pragma once

#include <string>

namespace nier {

  // Log file: <game>\nier_engine\engine.log (created on first use, truncated per run)
  void logInit(const std::wstring& gameDir);
  void log(const char* fmt, ...);
  // <game>\nier_engine\ (set by logInit)
  const std::wstring& engineDir();

}
