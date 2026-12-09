// SPDX-License-Identifier: GPL-2.0-or-later
/**********************************************************************

  Audacity: A Digital Audio Editor

  WavRecovery.h

**********************************************************************/

#ifndef __AUDACITY_WAV_RECOVERY__
#define __AUDACITY_WAV_RECOVERY__

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace WavRecovery {

class Error final : public std::runtime_error
{
public:
   using std::runtime_error::runtime_error;
};

class Cancelled final : public std::runtime_error
{
public:
   Cancelled()
      : std::runtime_error{"WAV recovery was cancelled."}
   {}
};

using ProgressCallback =
   std::function<bool(std::uint64_t copiedBytes, std::uint64_t totalBytes)>;

struct Report
{
   std::uint16_t encoding {};
   std::uint16_t channels {};
   std::uint32_t sampleRate {};
   std::uint16_t bitsPerSample {};
   std::uint64_t frames {};
   std::uint64_t dataBytes {};
   std::vector<std::string> repairs;
};

struct RawFormat
{
   std::uint16_t encoding { 1 };
   std::uint16_t channels { 1 };
   std::uint32_t sampleRate { 44100 };
   std::uint16_t bitsPerSample { 16 };
   std::uint64_t dataOffset {};
   bool bigEndian {};
};

// Builds a readable report with file metadata and any raw-mode assumptions.
std::string FormatRecoveryReport(
   const std::filesystem::path &original,
   const std::filesystem::path &recovered,
   const Report &report,
   const RawFormat *rawFormat);

struct Fragment
{
   std::uint64_t sourceOffset {};
   std::uint64_t byteSize {};
   std::uint64_t frameCount {};
};

struct FragmentReport
{
   std::uint16_t encoding {};
   std::uint16_t channels {};
   std::uint32_t sampleRate {};
   std::uint16_t bitsPerSample {};
   std::uint64_t fileSize {};
   std::vector<Fragment> fragments;
};

struct BatchResult
{
   std::filesystem::path input;
   std::filesystem::path output;
   Report report;
   std::optional<RawFormat> rawFormat;
   std::string error;
   bool success {};
   bool cancelled {};
};

// Finds contiguous complete data chunks that can be exported independently.
FragmentReport InspectFragments(const std::filesystem::path &input);

// Writes one WAV copy per found fragment.
std::vector<std::filesystem::path> RecoverFragments(
   const std::filesystem::path &input,
   const std::filesystem::path &directory,
   const std::string &baseName,
   const ProgressCallback &progress = {});

// Recovers regular WAV files into one directory and reports each outcome.
std::vector<BatchResult> RecoverBatch(
   const std::vector<std::filesystem::path> &inputs,
   const std::filesystem::path &directory,
   const ProgressCallback &progress = {});

// Applies one explicitly selected raw format to each selected input file.
std::vector<BatchResult> RecoverRawBatch(
   const std::vector<std::filesystem::path> &inputs,
   const std::filesystem::path &directory,
   const RawFormat &format,
   const ProgressCallback &progress = {});

// Creates a plain-text summary next to batch recovery outputs.
std::filesystem::path WriteBatchReport(
   const std::filesystem::path &directory,
   const std::vector<BatchResult> &results);

// Inspects a WAV file and reports the repairs recovery would make.
Report Inspect(const std::filesystem::path &input);

// Creates a new WAV copy and never overwrites an existing file.
Report Recover(const std::filesystem::path &input,
               const std::filesystem::path &output,
               const ProgressCallback &progress = {});

// Interprets headerless audio bytes using explicitly selected format settings.
Report InspectRaw(const std::filesystem::path &input, const RawFormat &format);

// Wraps headerless audio bytes in a WAV/RF64 header without changing the source.
Report RecoverRaw(const std::filesystem::path &input,
                  const std::filesystem::path &output,
                  const RawFormat &format,
                  const ProgressCallback &progress = {});

// Creates an MC7 package as a true 7z archive with a plain-text report.
void CreateRecoveryPackage(
   const std::filesystem::path &package,
   const std::filesystem::path &original,
   const std::filesystem::path &recovered,
   const std::string &reportText,
   const ProgressCallback &progress = {});

}

#endif
