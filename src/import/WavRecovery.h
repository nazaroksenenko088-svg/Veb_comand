// SPDX-License-Identifier: GPL-2.0-or-later
/**********************************************************************

  Audacity: A Digital Audio Editor

  WavRecovery.h

**********************************************************************/

#ifndef __AUDACITY_WAV_RECOVERY__
#define __AUDACITY_WAV_RECOVERY__

#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace WavRecovery {

class Error final : public std::runtime_error
{
public:
   using std::runtime_error::runtime_error;
};

struct Report
{
   std::uint16_t channels {};
   std::uint32_t sampleRate {};
   std::uint16_t bitsPerSample {};
   std::uint64_t frames {};
   std::uint64_t dataBytes {};
   std::vector<std::string> repairs;
};

// Creates a new WAV copy and never overwrites an existing file.
Report Recover(const std::filesystem::path &input,
               const std::filesystem::path &output);

}

#endif
