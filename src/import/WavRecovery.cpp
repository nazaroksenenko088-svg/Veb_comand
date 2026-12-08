// SPDX-License-Identifier: GPL-2.0-or-later
/**********************************************************************

  Audacity: A Digital Audio Editor

  WavRecovery.cpp

**********************************************************************/

#include "WavRecovery.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

using File = std::unique_ptr<FILE, int (*)(FILE *)>;

struct Format
{
   std::uint16_t encoding {};
   std::uint16_t channels {};
   std::uint32_t sampleRate {};
   std::uint32_t byteRate {};
   std::uint16_t blockAlign {};
   std::uint16_t bitsPerSample {};
};

struct Layout
{
   std::uint32_t riffSize {};
   std::uint64_t formatChunkOffset {};
   std::uint64_t dataChunkOffset {};
   std::uint64_t dataOffset {};
   std::uint64_t dataSize {};
   Format format;
   std::uint16_t expectedBlockAlign {};
   std::uint32_t expectedByteRate {};
   bool repairBlockAlign {};
   bool repairByteRate {};
   bool truncated {};
   bool missingDataPad {};
};

struct Patch
{
   std::uint64_t offset {};
   std::array<unsigned char, 4> bytes {};
   std::size_t size {};
};

[[noreturn]] void Fail(const std::string &message)
{
   throw WavRecovery::Error{message};
}

bool Seek(FILE *file, std::uint64_t offset)
{
#if defined(_WIN32)
   if (offset > static_cast<std::uint64_t>(std::numeric_limits<__int64>::max()))
      return false;
   return _fseeki64(file, static_cast<__int64>(offset), SEEK_SET) == 0;
#else
   if (offset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()))
      return false;
   return fseeko(file, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
}

std::uint64_t FileSize(FILE *file)
{
#if defined(_WIN32)
   if (_fseeki64(file, 0, SEEK_END) != 0)
      Fail("Could not seek to the end of the WAV file.");
   const auto size = _ftelli64(file);
#else
   if (fseeko(file, 0, SEEK_END) != 0)
      Fail("Could not seek to the end of the WAV file.");
   const auto size = ftello(file);
#endif
   if (size < 0)
      Fail("Could not determine the WAV file size.");
   return static_cast<std::uint64_t>(size);
}

void ReadAt(FILE *file, std::uint64_t offset, void *buffer, std::size_t size)
{
   if (!Seek(file, offset) || std::fread(buffer, 1, size, file) != size)
      Fail("The WAV file ended while reading its header.");
}

std::uint16_t ReadU16(const unsigned char *data)
{
   return static_cast<std::uint16_t>(data[0])
      | (static_cast<std::uint16_t>(data[1]) << 8);
}

std::uint32_t ReadU32(const unsigned char *data)
{
   return static_cast<std::uint32_t>(data[0])
      | (static_cast<std::uint32_t>(data[1]) << 8)
      | (static_cast<std::uint32_t>(data[2]) << 16)
      | (static_cast<std::uint32_t>(data[3]) << 24);
}

std::array<unsigned char, 2> EncodeU16(std::uint16_t value)
{
   return {{
      static_cast<unsigned char>(value),
      static_cast<unsigned char>(value >> 8)
   }};
}

std::array<unsigned char, 4> EncodeU32(std::uint32_t value)
{
   return {{
      static_cast<unsigned char>(value),
      static_cast<unsigned char>(value >> 8),
      static_cast<unsigned char>(value >> 16),
      static_cast<unsigned char>(value >> 24)
   }};
}

std::uint16_t ExpectedBlockAlign(const Format &format)
{
   if (format.encoding != 1 && format.encoding != 3)
      Fail("Only uncompressed PCM and IEEE-float WAV files are supported.");
   if (format.channels < 1 || format.channels > 32)
      Fail("The WAV channel count is outside the supported range (1-32).");
   if (format.sampleRate < 1 || format.sampleRate > 768000)
      Fail("The sample rate in the WAV header is invalid.");
   if (format.encoding == 1
       && format.bitsPerSample != 8 && format.bitsPerSample != 16
       && format.bitsPerSample != 24 && format.bitsPerSample != 32)
      Fail("The PCM bit depth is not supported.");
   if (format.encoding == 3
       && format.bitsPerSample != 32 && format.bitsPerSample != 64)
      Fail("The IEEE-float bit depth is not supported.");

   return static_cast<std::uint16_t>(
      format.channels * (format.bitsPerSample / 8));
}

Layout Parse(FILE *source, std::uint64_t fileSize)
{
   if (fileSize < 12)
      Fail("The file is too small to contain a RIFF/WAVE header.");
   if (fileSize - 8 > std::numeric_limits<std::uint32_t>::max())
      Fail("WAV files larger than 4 GiB are not supported yet.");

   std::array<unsigned char, 12> header {};
   ReadAt(source, 0, header.data(), header.size());
   if (std::memcmp(header.data(), "RIFF", 4) != 0
       || std::memcmp(header.data() + 8, "WAVE", 4) != 0)
      Fail("Only little-endian RIFF/WAVE files are supported.");

   Layout result;
   result.riffSize = ReadU32(header.data() + 4);
   std::uint64_t offset = 12;
   bool haveFormat = false;
   bool haveData = false;

   while (offset + 8 <= fileSize) {
      std::array<unsigned char, 8> chunkHeader {};
      ReadAt(source, offset, chunkHeader.data(), chunkHeader.size());
      const auto declaredSize = ReadU32(chunkHeader.data() + 4);
      const auto payloadOffset = offset + 8;
      const auto available = fileSize - payloadOffset;

      if (std::memcmp(chunkHeader.data(), "fmt ", 4) == 0) {
         if (haveFormat)
            Fail("The file contains multiple format chunks.");
         if (declaredSize < 16 || available < 16)
            Fail("The WAV format chunk is incomplete.");

         std::array<unsigned char, 16> formatData {};
         ReadAt(source, payloadOffset, formatData.data(), formatData.size());
         result.format = {
            ReadU16(formatData.data()),
            ReadU16(formatData.data() + 2),
            ReadU32(formatData.data() + 4),
            ReadU32(formatData.data() + 8),
            ReadU16(formatData.data() + 12),
            ReadU16(formatData.data() + 14)
         };
         result.formatChunkOffset = offset;
         haveFormat = true;
         if (declaredSize > available)
            Fail("The WAV format chunk size exceeds the file.");
      }
      else if (std::memcmp(chunkHeader.data(), "data", 4) == 0) {
         if (!haveFormat)
            Fail("The WAV data chunk appears before its format chunk.");
         if (haveData)
            Fail("The file contains multiple audio data chunks.");

         result.dataChunkOffset = offset;
         result.dataOffset = payloadOffset;
         result.dataSize = declaredSize;
         haveData = true;

         if (declaredSize > available) {
            result.truncated = true;
            result.dataSize = available;
            result.expectedBlockAlign = ExpectedBlockAlign(result.format);
            result.dataSize -= result.dataSize % result.expectedBlockAlign;
            if (result.dataSize == 0)
               Fail("No complete audio frames remain to recover.");
            break;
         }

         auto nextOffset = payloadOffset + declaredSize;
         if (declaredSize & 1) {
            if (nextOffset == fileSize) {
               result.missingDataPad = true;
               break;
            }
            ++nextOffset;
         }
         offset = nextOffset;
         continue;
      }
      else if (declaredSize > available) {
         Fail("A non-audio WAV chunk has an invalid size; refusing to guess its contents.");
      }

      const auto nextOffset =
         payloadOffset + declaredSize + (declaredSize & 1);
      if (nextOffset > fileSize)
         Fail("A WAV chunk is missing its required padding byte.");
      offset = nextOffset;
   }

   if (!haveFormat)
      Fail("The WAV format chunk could not be found.");
   if (!haveData)
      Fail("The WAV audio data chunk could not be found.");
   if (!result.truncated && !result.missingDataPad && offset != fileSize)
      Fail("Trailing bytes do not form a complete RIFF chunk.");

   result.expectedBlockAlign = ExpectedBlockAlign(result.format);
   if (!result.truncated && result.dataSize % result.expectedBlockAlign)
      Fail("The WAV data ends with an incomplete frame; refusing to guess.");

   const auto expectedByteRate =
      static_cast<std::uint64_t>(result.format.sampleRate)
      * result.expectedBlockAlign;
   if (expectedByteRate > std::numeric_limits<std::uint32_t>::max())
      Fail("The WAV byte rate exceeds the format's supported range.");

   result.expectedByteRate = static_cast<std::uint32_t>(expectedByteRate);
   result.repairBlockAlign =
      result.format.blockAlign != result.expectedBlockAlign;
   result.repairByteRate =
      result.format.byteRate != result.expectedByteRate;
   return result;
}

File OpenInput(const std::filesystem::path &path)
{
#if defined(_WIN32)
   return File{_wfopen(path.c_str(), L"rb"), &std::fclose};
#else
   return File{std::fopen(path.c_str(), "rb"), &std::fclose};
#endif
}

File CreateOutputExclusive(const std::filesystem::path &path)
{
#if defined(_WIN32)
   const auto descriptor = _wopen(
      path.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
      _S_IREAD | _S_IWRITE);
   if (descriptor < 0)
      return File{nullptr, &std::fclose};
   auto *file = _fdopen(descriptor, "wb");
   if (!file)
      _close(descriptor);
#else
   const auto descriptor = ::open(
      path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
   if (descriptor < 0)
      return File{nullptr, &std::fclose};
   auto *file = fdopen(descriptor, "wb");
   if (!file)
      ::close(descriptor);
#endif
   return File{file, &std::fclose};
}

void WriteAt(FILE *file, std::uint64_t offset,
             const unsigned char *data, std::size_t size)
{
   if (!Seek(file, offset) || std::fwrite(data, 1, size, file) != size)
      Fail("Could not write the recovered WAV file.");
}

void CopyBytes(FILE *source, FILE *destination, std::uint64_t size)
{
   std::array<unsigned char, 1024 * 1024> buffer {};
   while (size) {
      const auto amount = static_cast<std::size_t>(
         std::min<std::uint64_t>(size, buffer.size()));
      if (std::fread(buffer.data(), 1, amount, source) != amount)
         Fail("The source file changed while it was being recovered.");
      if (std::fwrite(buffer.data(), 1, amount, destination) != amount)
         Fail("Could not write the recovered WAV file.");
      size -= amount;
   }
}

void WritePatch(std::vector<Patch> &patches, std::uint64_t offset,
                const unsigned char *bytes,
                std::size_t size)
{
   Patch patch;
   patch.offset = offset;
   std::copy_n(bytes, size, patch.bytes.begin());
   patch.size = size;
   patches.push_back(patch);
}

}

WavRecovery::Report WavRecovery::Recover(
   const std::filesystem::path &input,
   const std::filesystem::path &output)
{
   auto source = OpenInput(input);
   if (!source)
      Fail("Could not open the original audio file.");

   const auto fileSize = FileSize(source.get());
   const auto layout = Parse(source.get(), fileSize);

   const auto padSize = static_cast<std::uint64_t>(
      (layout.dataSize & 1)
      && (layout.truncated || layout.missingDataPad));
   const auto copiedSize = layout.truncated
      ? layout.dataOffset + layout.dataSize
      : fileSize;
   const auto outputSize = copiedSize + padSize;
   if (outputSize < 8
       || outputSize - 8 > std::numeric_limits<std::uint32_t>::max())
      Fail("The recovered WAV would exceed the RIFF size limit.");

   Report report;
   report.channels = layout.format.channels;
   report.sampleRate = layout.format.sampleRate;
   report.bitsPerSample = layout.format.bitsPerSample;
   report.dataBytes = layout.dataSize;
   report.frames = layout.dataSize / layout.expectedBlockAlign;

   if (layout.truncated)
      report.repairs.emplace_back("Trimmed the incomplete final audio frame.");
   if (layout.missingDataPad)
      report.repairs.emplace_back("Restored the missing RIFF padding byte.");
   if (layout.repairBlockAlign)
      report.repairs.emplace_back("Corrected the WAV block alignment.");
   if (layout.repairByteRate)
      report.repairs.emplace_back("Corrected the WAV byte rate.");
   if (layout.riffSize != outputSize - 8)
      report.repairs.emplace_back("Corrected the RIFF file size.");
   if (layout.truncated)
      report.repairs.emplace_back("Corrected the data chunk size.");

   File destination = CreateOutputExclusive(output);
   if (!destination)
      Fail("The output file could not be created. It may already exist.");

   bool completed = false;
   try {
      if (!Seek(source.get(), 0))
         Fail("Could not rewind the original audio file.");
      CopyBytes(source.get(), destination.get(), copiedSize);
      if (padSize) {
         const unsigned char padding = 0;
         if (std::fwrite(&padding, 1, 1, destination.get()) != 1)
            Fail("Could not write the recovered WAV file.");
      }

      std::vector<Patch> patches;
      const auto riffSize = EncodeU32(static_cast<std::uint32_t>(outputSize - 8));
      WritePatch(patches, 4, riffSize.data(), riffSize.size());

      if (layout.repairBlockAlign) {
         const auto blockAlign = EncodeU16(layout.expectedBlockAlign);
         WritePatch(patches,
                    layout.formatChunkOffset + 20,
                    blockAlign.data(), blockAlign.size());
      }
      if (layout.repairByteRate) {
         const auto byteRate = EncodeU32(layout.expectedByteRate);
         WritePatch(patches,
                    layout.formatChunkOffset + 16,
                    byteRate.data(), byteRate.size());
      }
      if (layout.truncated) {
         const auto dataSize = EncodeU32(
            static_cast<std::uint32_t>(layout.dataSize));
         WritePatch(patches,
                    layout.dataChunkOffset + 4,
                    dataSize.data(), dataSize.size());
      }

      for (const auto &patch : patches)
         WriteAt(destination.get(), patch.offset, patch.bytes.data(), patch.size);

      if (std::fflush(destination.get()) != 0)
         Fail("Could not flush the recovered WAV file to disk.");
      auto *outputFile = destination.release();
      if (std::fclose(outputFile) != 0)
         Fail("Could not close the recovered WAV file.");
      completed = true;
   }
   catch (...) {
      destination.reset();
      std::error_code ignored;
      std::filesystem::remove(output, ignored);
      throw;
   }

   destination.reset();
   if (!completed) {
      std::error_code ignored;
      std::filesystem::remove(output, ignored);
      Fail("WAV recovery did not complete.");
   }

   return report;
}
