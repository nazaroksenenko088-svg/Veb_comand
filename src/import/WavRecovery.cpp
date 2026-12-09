// SPDX-License-Identifier: GPL-2.0-or-later
/**********************************************************************

  Audacity: A Digital Audio Editor

  WavRecovery.cpp

**********************************************************************/

#include "WavRecovery.h"

#if !defined(WAV_RECOVERY_NO_LIBARCHIVE)
#include <archive.h>
#include <archive_entry.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>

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
   std::uint64_t riffSize {};
   std::uint64_t ds64DataSize {};
   std::uint64_t ds64SampleCount {};
   std::uint64_t ds64RiffSizeOffset {};
   std::uint64_t ds64DataSizeOffset {};
   std::uint64_t ds64SampleCountOffset {};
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
   bool rf64 {};
   bool haveDs64 {};
   bool dataChunkSizeIsSentinel {};
};

struct Patch
{
   std::uint64_t offset {};
   std::array<unsigned char, 8> bytes {};
   std::size_t size {};
};

struct RecoveryPlan
{
   Layout layout;
   std::uint64_t copiedSize {};
   std::uint64_t outputSize {};
   std::uint64_t padSize {};
   WavRecovery::Report report;
};

struct RawPlan
{
   WavRecovery::Report report;
   std::uint64_t dataOffset {};
   std::uint64_t outputSize {};
   std::uint64_t padSize {};
   std::uint16_t blockAlign {};
   std::uint16_t bytesPerSample {};
   std::uint32_t byteRate {};
   bool rf64 {};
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

std::uint64_t ReadU64(const unsigned char *data)
{
   return static_cast<std::uint64_t>(ReadU32(data))
      | (static_cast<std::uint64_t>(ReadU32(data + 4)) << 32);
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

std::array<unsigned char, 8> EncodeU64(std::uint64_t value)
{
   std::array<unsigned char, 8> bytes {};
   for (unsigned index = 0; index < bytes.size(); ++index)
      bytes[index] = static_cast<unsigned char>(value >> (index * 8));
   return bytes;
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

   std::array<unsigned char, 12> header {};
   ReadAt(source, 0, header.data(), header.size());
   const bool rf64 = std::memcmp(header.data(), "RF64", 4) == 0;
   if ((!rf64 && std::memcmp(header.data(), "RIFF", 4) != 0)
       || std::memcmp(header.data() + 8, "WAVE", 4) != 0)
      Fail("Only little-endian RIFF/WAVE and RF64 files are supported.");
   if (!rf64 && fileSize - 8 > std::numeric_limits<std::uint32_t>::max())
      Fail("WAV files larger than 4 GiB must use the RF64 format.");
   if (rf64 && ReadU32(header.data() + 4)
                   != std::numeric_limits<std::uint32_t>::max())
      Fail("The RF64 header is missing its required size marker.");

   Layout result;
   result.rf64 = rf64;
   if (!rf64)
      result.riffSize = ReadU32(header.data() + 4);
   std::uint64_t offset = 12;
   bool haveFormat = false;
   bool haveData = false;
   std::uint64_t ds64TableOffset {};
   std::uint32_t ds64TableLength {};
   std::uint32_t ds64TableIndex {};

   while (offset + 8 <= fileSize) {
      std::array<unsigned char, 8> chunkHeader {};
      ReadAt(source, offset, chunkHeader.data(), chunkHeader.size());
      const auto declaredSize32 = ReadU32(chunkHeader.data() + 4);
      auto declaredSize = static_cast<std::uint64_t>(declaredSize32);
      const auto payloadOffset = offset + 8;
      const auto available = fileSize - payloadOffset;

      if (std::memcmp(chunkHeader.data(), "ds64", 4) == 0 && rf64) {
         if (result.haveDs64 || offset != 12)
            Fail("The RF64 ds64 chunk must appear once, immediately after the header.");
         if (declaredSize < 28 || available < 28)
            Fail("The RF64 ds64 chunk is incomplete.");

         std::array<unsigned char, 28> ds64Data {};
         ReadAt(source, payloadOffset, ds64Data.data(), ds64Data.size());
         const auto tableLength = ReadU32(ds64Data.data() + 24);
         if (tableLength > (declaredSize - 28) / 12)
            Fail("The RF64 ds64 table exceeds its declared chunk size.");
         result.riffSize = ReadU64(ds64Data.data());
         result.ds64DataSize = ReadU64(ds64Data.data() + 8);
         result.ds64SampleCount = ReadU64(ds64Data.data() + 16);
         ds64TableOffset = payloadOffset + 28;
         ds64TableLength = tableLength;
         result.ds64RiffSizeOffset = payloadOffset;
         result.ds64DataSizeOffset = payloadOffset + 8;
         result.ds64SampleCountOffset = payloadOffset + 16;
         result.haveDs64 = true;
         const auto nextOffset =
            payloadOffset + declaredSize + (declaredSize & 1);
         if (nextOffset > fileSize)
            Fail("The RF64 ds64 chunk is missing its required padding byte.");
         offset = nextOffset;
         continue;
      }

      if (rf64
          && declaredSize32 == std::numeric_limits<std::uint32_t>::max()
          && std::memcmp(chunkHeader.data(), "data", 4) != 0) {
         if (!result.haveDs64 || ds64TableIndex >= ds64TableLength)
            Fail("An RF64 chunk is missing its ds64 size entry.");
         std::array<unsigned char, 12> tableEntry {};
         ReadAt(source,
                ds64TableOffset + static_cast<std::uint64_t>(ds64TableIndex) * 12,
                tableEntry.data(), tableEntry.size());
         if (std::memcmp(tableEntry.data(), chunkHeader.data(), 4) != 0)
            Fail("The RF64 ds64 table does not match the chunk order.");
         declaredSize = ReadU64(tableEntry.data() + 4);
         ++ds64TableIndex;
      }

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
         if (rf64 && !result.haveDs64)
            Fail("The RF64 ds64 chunk could not be found before the audio data.");

         const auto dataSize = rf64
            ? result.ds64DataSize
            : declaredSize;

         result.dataChunkOffset = offset;
         result.dataOffset = payloadOffset;
         result.dataSize = dataSize;
         result.dataChunkSizeIsSentinel =
            declaredSize32 == std::numeric_limits<std::uint32_t>::max();
         haveData = true;

         if (dataSize > available) {
            result.truncated = true;
            result.dataSize = available;
            result.expectedBlockAlign = ExpectedBlockAlign(result.format);
            result.dataSize -= result.dataSize % result.expectedBlockAlign;
            if (result.dataSize == 0)
               Fail("No complete audio frames remain to recover.");
            break;
         }

         auto nextOffset = payloadOffset + dataSize;
         if (dataSize & 1) {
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
   if (rf64 && !result.haveDs64)
      Fail("The RF64 ds64 chunk could not be found.");
   if (rf64 && !result.truncated && ds64TableIndex != ds64TableLength)
      Fail("The RF64 ds64 table contains unused chunk size entries.");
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

RecoveryPlan MakePlan(FILE *source)
{
   const auto fileSize = FileSize(source);
   RecoveryPlan plan;
   plan.layout = Parse(source, fileSize);

   const auto &layout = plan.layout;
   plan.padSize = static_cast<std::uint64_t>(
      (layout.dataSize & 1)
      && (layout.truncated || layout.missingDataPad));
   plan.copiedSize = layout.truncated
      ? layout.dataOffset + layout.dataSize
      : fileSize;
   plan.outputSize = plan.copiedSize + plan.padSize;
   if (plan.outputSize < 8
       || (!layout.rf64
           && plan.outputSize - 8
                 > std::numeric_limits<std::uint32_t>::max()))
      Fail("The recovered WAV would exceed the RIFF size limit; RF64 input is required.");

   auto &report = plan.report;
   report.encoding = layout.format.encoding;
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
   if (layout.rf64) {
      if (layout.riffSize != plan.outputSize - 8)
         report.repairs.emplace_back("Corrected the RF64 file size.");
      if (layout.ds64DataSize != layout.dataSize)
         report.repairs.emplace_back("Corrected the RF64 data size.");
      if (layout.ds64SampleCount != report.frames)
         report.repairs.emplace_back("Corrected the RF64 sample count.");
      if (!layout.dataChunkSizeIsSentinel)
         report.repairs.emplace_back("Corrected the RF64 data chunk size marker.");
   }
   else {
      if (layout.riffSize != plan.outputSize - 8)
         report.repairs.emplace_back("Corrected the RIFF file size.");
      if (layout.truncated)
         report.repairs.emplace_back("Corrected the data chunk size.");
   }

   return plan;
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

void CopyBytes(FILE *source, FILE *destination, std::uint64_t size,
               std::uint64_t totalSize,
               const WavRecovery::ProgressCallback &progress)
{
   std::array<unsigned char, 1024 * 1024> buffer {};
   auto copied = std::uint64_t {};
   if (progress && !progress(copied, totalSize))
      throw WavRecovery::Cancelled{};

   while (size) {
      const auto amount = static_cast<std::size_t>(
         std::min<std::uint64_t>(size, buffer.size()));
      if (std::fread(buffer.data(), 1, amount, source) != amount)
         Fail("The source file changed while it was being recovered.");
      if (std::fwrite(buffer.data(), 1, amount, destination) != amount)
         Fail("Could not write the recovered WAV file.");
      size -= amount;
      copied += amount;
      if (progress && !progress(copied, totalSize))
         throw WavRecovery::Cancelled{};
   }
}

RawPlan MakeRawPlan(FILE *source, const WavRecovery::RawFormat &rawFormat)
{
   const auto fileSize = FileSize(source);
   if (rawFormat.dataOffset >= fileSize)
      Fail("The selected raw audio offset is outside the file.");

   Format format {
      rawFormat.encoding,
      rawFormat.channels,
      rawFormat.sampleRate,
      0,
      0,
      rawFormat.bitsPerSample
   };
   RawPlan plan;
   plan.blockAlign = ExpectedBlockAlign(format);
   plan.bytesPerSample = rawFormat.bitsPerSample / 8;
   plan.byteRate = static_cast<std::uint32_t>(
      static_cast<std::uint64_t>(rawFormat.sampleRate) * plan.blockAlign);
   plan.dataOffset = rawFormat.dataOffset;

   const auto available = fileSize - plan.dataOffset;
   const auto dataBytes = available - available % plan.blockAlign;
   if (dataBytes == 0)
      Fail("No complete audio frames remain at the selected raw offset.");

   auto &report = plan.report;
   report.encoding = rawFormat.encoding;
   report.channels = rawFormat.channels;
   report.sampleRate = rawFormat.sampleRate;
   report.bitsPerSample = rawFormat.bitsPerSample;
   report.dataBytes = dataBytes;
   report.frames = dataBytes / plan.blockAlign;
   report.repairs.emplace_back(
      "Audio format was assumed from the selected raw settings.");
   if (dataBytes != available) {
      report.repairs.emplace_back(
         "Discarded trailing bytes that do not form a complete audio frame.");
   }
   if (rawFormat.bigEndian && plan.bytesPerSample > 1)
      report.repairs.emplace_back("Converted big-endian samples to little-endian WAV.");

   plan.padSize = dataBytes & 1;
   constexpr std::uint64_t riffHeaderSize = 44;
   constexpr std::uint64_t rf64HeaderSize = 80;
   plan.outputSize = riffHeaderSize + dataBytes + plan.padSize;
   plan.rf64 = plan.outputSize - 8
      > std::numeric_limits<std::uint32_t>::max();
   if (plan.rf64)
      plan.outputSize = rf64HeaderSize + dataBytes + plan.padSize;
   return plan;
}

void WriteBytes(FILE *file, const void *data, std::size_t size)
{
   if (std::fwrite(data, 1, size, file) != size)
      Fail("Could not write the recovered WAV header.");
}

void WriteLittleU16(FILE *file, std::uint16_t value)
{
   const auto bytes = EncodeU16(value);
   WriteBytes(file, bytes.data(), bytes.size());
}

void WriteLittleU32(FILE *file, std::uint32_t value)
{
   const auto bytes = EncodeU32(value);
   WriteBytes(file, bytes.data(), bytes.size());
}

void WriteLittleU64(FILE *file, std::uint64_t value)
{
   const auto bytes = EncodeU64(value);
   WriteBytes(file, bytes.data(), bytes.size());
}

void WriteRawWavHeader(FILE *file, const RawPlan &plan,
                       const WavRecovery::RawFormat &format)
{
   const auto riffSize = plan.outputSize - 8;
   if (plan.rf64) {
      WriteBytes(file, "RF64", 4);
      WriteLittleU32(file, std::numeric_limits<std::uint32_t>::max());
      WriteBytes(file, "WAVEds64", 8);
      WriteLittleU32(file, 28);
      WriteLittleU64(file, riffSize);
      WriteLittleU64(file, plan.report.dataBytes);
      WriteLittleU64(file, plan.report.frames);
      WriteLittleU32(file, 0);
   }
   else {
      WriteBytes(file, "RIFF", 4);
      WriteLittleU32(file, static_cast<std::uint32_t>(riffSize));
      WriteBytes(file, "WAVE", 4);
   }

   WriteBytes(file, "fmt ", 4);
   WriteLittleU32(file, 16);
   WriteLittleU16(file, format.encoding);
   WriteLittleU16(file, format.channels);
   WriteLittleU32(file, format.sampleRate);
   WriteLittleU32(file, plan.byteRate);
   WriteLittleU16(file, plan.blockAlign);
   WriteLittleU16(file, format.bitsPerSample);
   WriteBytes(file, "data", 4);
   WriteLittleU32(
      file,
      plan.rf64
         ? std::numeric_limits<std::uint32_t>::max()
         : static_cast<std::uint32_t>(plan.report.dataBytes));
}

void CopyRawAudio(FILE *source, FILE *destination, std::uint64_t size,
                  const WavRecovery::RawFormat &format,
                  const RawPlan &plan,
                  const WavRecovery::ProgressCallback &progress)
{
   std::array<unsigned char, 1024 * 1024> buffer {};
   const auto chunkCapacity =
      buffer.size() - buffer.size() % plan.blockAlign;
   auto copied = std::uint64_t {};
   if (progress && !progress(copied, plan.report.dataBytes))
      throw WavRecovery::Cancelled{};

   while (size) {
      const auto amount = static_cast<std::size_t>(
         std::min<std::uint64_t>(size, chunkCapacity));
      if (std::fread(buffer.data(), 1, amount, source) != amount)
         Fail("The source file changed while it was being recovered.");

      if (format.bigEndian && plan.bytesPerSample > 1) {
         for (std::size_t sample = 0; sample < amount;
              sample += plan.bytesPerSample) {
            std::reverse(
               buffer.begin() + sample,
               buffer.begin() + sample + plan.bytesPerSample);
         }
      }

      if (std::fwrite(buffer.data(), 1, amount, destination) != amount)
         Fail("Could not write the recovered WAV file.");
      size -= amount;
      copied += amount;
      if (progress && !progress(copied, plan.report.dataBytes))
         throw WavRecovery::Cancelled{};
   }
}

void WritePatch(std::vector<Patch> &patches, std::uint64_t offset,
                const unsigned char *bytes,
                std::size_t size)
{
   if (size > Patch{}.bytes.size())
      Fail("The WAV recovery patch is too large.");
   Patch patch;
   patch.offset = offset;
   std::copy_n(bytes, size, patch.bytes.begin());
   patch.size = size;
   patches.push_back(patch);
}

#if !defined(WAV_RECOVERY_NO_LIBARCHIVE)
struct ArchiveOutput
{
   FILE *file {};
};

int ArchiveOpen(struct archive *, void *)
{
   return ARCHIVE_OK;
}

la_ssize_t ArchiveWrite(struct archive *archive, void *clientData,
                        const void *buffer, std::size_t length)
{
   auto *output = static_cast<ArchiveOutput *>(clientData);
   const auto written = std::fwrite(buffer, 1, length, output->file);
   if (written != length) {
      archive_set_error(archive, errno, "Could not write recovery package.");
      return -1;
   }
   return static_cast<la_ssize_t>(written);
}

int ArchiveClose(struct archive *archive, void *clientData)
{
   auto *output = static_cast<ArchiveOutput *>(clientData);
   if (std::fflush(output->file) != 0) {
      archive_set_error(archive, errno, "Could not flush recovery package.");
      return ARCHIVE_FATAL;
   }
   return ARCHIVE_OK;
}

void AddArchiveFile(struct archive *writer, const std::string &entryName,
                    const std::filesystem::path &path,
                    std::uint64_t &copiedBytes,
                    std::uint64_t totalBytes,
                    const WavRecovery::ProgressCallback &progress)
{
   auto input = OpenInput(path);
   if (!input)
      Fail("Could not open a recovery package source file.");
   const auto fileSize = FileSize(input.get());
   if (!Seek(input.get(), 0))
      Fail("Could not rewind a recovery package source file.");

   auto *entry = archive_entry_new();
   if (!entry)
      Fail("Could not create a recovery package entry.");
   archive_entry_set_pathname(entry, entryName.c_str());
   archive_entry_set_filetype(entry, AE_IFREG);
   archive_entry_set_perm(entry, 0644);
   archive_entry_set_size(entry, static_cast<la_int64_t>(fileSize));
   const auto headerResult = archive_write_header(writer, entry);
   archive_entry_free(entry);
   if (headerResult != ARCHIVE_OK)
      Fail(archive_error_string(writer)
         ? archive_error_string(writer)
         : "Could not write recovery package entry.");

   std::array<unsigned char, 1024 * 1024> buffer {};
   auto remaining = fileSize;
   while (remaining) {
      const auto amount = static_cast<std::size_t>(
         std::min<std::uint64_t>(remaining, buffer.size()));
      if (std::fread(buffer.data(), 1, amount, input.get()) != amount)
         Fail("A recovery package source file changed while it was being read.");
      const auto written =
         archive_write_data(writer, buffer.data(), amount);
      if (written < 0 || static_cast<std::size_t>(written) != amount)
         Fail(archive_error_string(writer)
            ? archive_error_string(writer)
            : "Could not write recovery package data.");
      remaining -= amount;
      copiedBytes += amount;
      if (progress && !progress(copiedBytes, totalBytes))
         throw WavRecovery::Cancelled{};
   }

   if (archive_write_finish_entry(writer) != ARCHIVE_OK)
      Fail(archive_error_string(writer)
         ? archive_error_string(writer)
         : "Could not finish recovery package entry.");
}
#endif

WavRecovery::FragmentReport ScanFragments(FILE *source)
{
   const auto fileSize = FileSize(source);
   if (fileSize < 12)
      Fail("The file is too small to contain a WAV header.");

   std::array<unsigned char, 12> header {};
   ReadAt(source, 0, header.data(), header.size());
   const bool rf64 = std::memcmp(header.data(), "RF64", 4) == 0;
   if ((!rf64 && std::memcmp(header.data(), "RIFF", 4) != 0)
       || std::memcmp(header.data() + 8, "WAVE", 4) != 0)
      Fail("Only RIFF/WAVE or RF64 files can be scanned for fragments.");

   WavRecovery::FragmentReport report;
   report.fileSize = fileSize;
   Format format {};
   std::uint64_t ds64DataSize {};
   bool haveFormat {};
   bool haveDs64 {};

   std::uint64_t offset = 12;
   while (offset + 8 <= fileSize) {
      std::array<unsigned char, 8> chunkHeader {};
      ReadAt(source, offset, chunkHeader.data(), chunkHeader.size());
      const auto declared32 = ReadU32(chunkHeader.data() + 4);
      auto declared = static_cast<std::uint64_t>(declared32);
      const auto payload = offset + 8;
      const auto available = fileSize - payload;

      if (rf64 && std::memcmp(chunkHeader.data(), "ds64", 4) == 0) {
         if (declared32 < 28 || available < 28)
            break;
         std::array<unsigned char, 28> ds64 {};
         ReadAt(source, payload, ds64.data(), ds64.size());
         ds64DataSize = ReadU64(ds64.data() + 8);
         haveDs64 = true;
         declared = declared32;
      }
      else if (std::memcmp(chunkHeader.data(), "fmt ", 4) == 0) {
         if (declared32 < 16 || available < 16)
            break;
         std::array<unsigned char, 16> fmt {};
         ReadAt(source, payload, fmt.data(), fmt.size());
         format = {
            ReadU16(fmt.data()),
            ReadU16(fmt.data() + 2),
            ReadU32(fmt.data() + 4),
            ReadU32(fmt.data() + 8),
            ReadU16(fmt.data() + 12),
            ReadU16(fmt.data() + 14)
         };
         haveFormat = true;
      }
      else if (std::memcmp(chunkHeader.data(), "data", 4) == 0
               && haveFormat) {
         const auto blockAlign = ExpectedBlockAlign(format);
         auto fragmentSize = rf64
            ? (haveDs64 ? ds64DataSize : declared)
            : declared;
         if (fragmentSize > available)
            fragmentSize = available;
         fragmentSize -= fragmentSize % blockAlign;
         if (fragmentSize > 0) {
            report.fragments.push_back({
               payload,
               fragmentSize,
               fragmentSize / blockAlign
            });
         }
      }

      if (declared == 0)
         declared = 8;
      const auto next =
         payload + declared + (declared & 1);
      if (next <= offset)
         break;
      offset = next;
      if (offset > fileSize)
         break;
   }

   if (!haveFormat)
      Fail("The WAV format chunk could not be found.");
   report.encoding = format.encoding;
   report.channels = format.channels;
   report.sampleRate = format.sampleRate;
   report.bitsPerSample = format.bitsPerSample;
   if (report.fragments.empty())
      Fail("No complete recoverable audio fragments were found.");
   return report;
}

void WriteFragmentHeader(FILE *file, const WavRecovery::FragmentReport &report,
                         std::uint64_t dataSize)
{
   if (dataSize > std::numeric_limits<std::uint32_t>::max()) {
      const auto riffSize = dataSize + 72;
      WriteBytes(file, "RF64", 4);
      WriteLittleU32(file, std::numeric_limits<std::uint32_t>::max());
      WriteBytes(file, "WAVEds64", 8);
      WriteLittleU32(file, 28);
      WriteLittleU64(file, riffSize);
      WriteLittleU64(file, dataSize);
      const auto blockAlign =
         static_cast<std::uint16_t>(
            report.channels * (report.bitsPerSample / 8));
      WriteLittleU64(file, dataSize / blockAlign);
      WriteLittleU32(file, 0);
   }
   else {
      WriteBytes(file, "RIFF", 4);
      WriteLittleU32(file,
         static_cast<std::uint32_t>(dataSize + 36));
      WriteBytes(file, "WAVE", 4);
   }

   const auto blockAlign =
      static_cast<std::uint16_t>(
         report.channels * (report.bitsPerSample / 8));
   WriteBytes(file, "fmt ", 4);
   WriteLittleU32(file, 16);
   WriteLittleU16(file, report.encoding);
   WriteLittleU16(file, report.channels);
   WriteLittleU32(file, report.sampleRate);
   WriteLittleU32(
      file, static_cast<std::uint32_t>(
         static_cast<std::uint64_t>(report.sampleRate) * blockAlign));
   WriteLittleU16(file, blockAlign);
   WriteLittleU16(file, report.bitsPerSample);
   WriteBytes(file, "data", 4);
   WriteLittleU32(
      file,
      dataSize > std::numeric_limits<std::uint32_t>::max()
         ? std::numeric_limits<std::uint32_t>::max()
         : static_cast<std::uint32_t>(dataSize));
}

}

WavRecovery::FragmentReport WavRecovery::InspectFragments(
   const std::filesystem::path &input)
{
   auto source = OpenInput(input);
   if (!source)
      Fail("Could not open the original audio file.");
   return ScanFragments(source.get());
}

std::vector<std::filesystem::path> WavRecovery::RecoverFragments(
   const std::filesystem::path &input,
   const std::filesystem::path &directory,
   const std::string &baseName,
   const ProgressCallback &progress)
{
   auto source = OpenInput(input);
   if (!source)
      Fail("Could not open the original audio file.");
   const auto report = ScanFragments(source.get());
   if (baseName.empty())
      Fail("A fragment base name is required.");

   std::error_code error;
   std::filesystem::create_directories(directory, error);
   if (error)
      Fail("Could not create the fragment output directory.");

   std::vector<std::filesystem::path> outputs;
   std::uint64_t totalBytes {};
   for (const auto &fragment : report.fragments)
      totalBytes += fragment.byteSize;
   std::uint64_t copiedBytes {};
   if (progress && !progress(copiedBytes, totalBytes))
      throw WavRecovery::Cancelled{};

   for (std::size_t index = 0; index < report.fragments.size(); ++index) {
      const auto &fragment = report.fragments[index];
      auto output = directory
         / (baseName + "_fragment_"
            + (index < 9 ? "0" : "")
            + std::to_string(index + 1)
            + ".wav");
      if (std::filesystem::exists(output))
         Fail("A fragment output file already exists. Choose an empty directory.");

      auto destination = CreateOutputExclusive(output);
      if (!destination)
         Fail("Could not create a fragment output file.");

      try {
         WriteFragmentHeader(destination.get(), report, fragment.byteSize);
         if (!Seek(source.get(), fragment.sourceOffset))
            Fail("Could not seek to a recoverable audio fragment.");
         CopyBytes(
            source.get(), destination.get(), fragment.byteSize,
            totalBytes,
            [&progress, &copiedBytes, totalBytes](std::uint64_t copied,
                                      std::uint64_t) {
               if (!progress)
                  return true;
               return progress(copiedBytes + copied, totalBytes);
            });
         copiedBytes += fragment.byteSize;
         if (progress && !progress(copiedBytes, totalBytes))
            throw WavRecovery::Cancelled{};

         if (std::fflush(destination.get()) != 0)
            Fail("Could not flush a fragment output file.");
         auto *outputFile = destination.release();
         if (std::fclose(outputFile) != 0)
            Fail("Could not close a fragment output file.");
         outputs.push_back(output);
      }
      catch (...) {
         destination.reset();
         std::error_code ignored;
         std::filesystem::remove(output, ignored);
         for (const auto &completed : outputs)
            std::filesystem::remove(completed, ignored);
         throw;
      }
   }

   return outputs;
}

namespace {

std::vector<WavRecovery::BatchResult> RecoverBatchImpl(
   const std::vector<std::filesystem::path> &inputs,
   const std::filesystem::path &directory,
   const WavRecovery::ProgressCallback &progress,
   const WavRecovery::RawFormat *rawFormat)
{
   if (inputs.empty())
      throw WavRecovery::Error{"No input files were selected."};

   std::error_code error;
   std::filesystem::create_directories(directory, error);
   if (error)
      throw WavRecovery::Error{"Could not create the batch output directory."};

   std::vector<WavRecovery::BatchResult> results;
   results.reserve(inputs.size());
   const auto fileCount = static_cast<std::uint64_t>(inputs.size());
   for (std::size_t index = 0; index < inputs.size(); ++index) {
      WavRecovery::BatchResult result;
      result.input = inputs[index];
      if (rawFormat)
         result.rawFormat = *rawFormat;
      result.output = directory
         / (inputs[index].stem().string() + "_recovered.wav");

      if (std::filesystem::exists(result.output)) {
         std::uint64_t suffix = 2;
         do {
            result.output = directory
               / (inputs[index].stem().string()
                  + "_recovered_" + std::to_string(suffix++) + ".wav");
         } while (std::filesystem::exists(result.output));
      }

      try {
         const auto fileProgress =
            [&progress, index, fileCount](std::uint64_t copied,
                                          std::uint64_t total) {
               if (!progress)
                  return true;
               const auto fileNumber = static_cast<std::uint64_t>(index);
               const auto base =
                  fileCount ? fileNumber * 1000000u / fileCount : 0u;
               const auto withinFile =
                  total ? copied * 1000000u / total : 1000000u;
               return progress(
                  base + withinFile / fileCount,
                  1000000u);
            };
         if (rawFormat)
            result.report = WavRecovery::RecoverRaw(
               result.input, result.output, *rawFormat, fileProgress);
         else
            result.report = WavRecovery::Recover(
               result.input, result.output, fileProgress);
         result.success = true;
      }
      catch (const WavRecovery::Cancelled &) {
         result.error = "Cancelled.";
         result.cancelled = true;
         results.push_back(std::move(result));
         break;
      }
      catch (const std::exception &caught) {
         result.error = caught.what();
         std::error_code ignored;
         std::filesystem::remove(result.output, ignored);
      }
      results.push_back(std::move(result));
   }
   return results;
}

}

std::vector<WavRecovery::BatchResult> WavRecovery::RecoverBatch(
   const std::vector<std::filesystem::path> &inputs,
   const std::filesystem::path &directory,
   const ProgressCallback &progress)
{
   return RecoverBatchImpl(inputs, directory, progress, nullptr);
}

std::vector<WavRecovery::BatchResult> WavRecovery::RecoverRawBatch(
   const std::vector<std::filesystem::path> &inputs,
   const std::filesystem::path &directory,
   const RawFormat &format,
   const ProgressCallback &progress)
{
   return RecoverBatchImpl(inputs, directory, progress, &format);
}

std::filesystem::path WavRecovery::WriteBatchReport(
   const std::filesystem::path &directory,
   const std::vector<BatchResult> &results)
{
   std::error_code error;
   std::filesystem::create_directories(directory, error);
   if (error)
      Fail("Could not create the batch report directory.");

   auto reportPath = directory / "batch_recovery_report.txt";
   std::uint64_t suffix = 2;
   while (std::filesystem::exists(reportPath)) {
      reportPath = directory
         / ("batch_recovery_report_" + std::to_string(suffix++) + ".txt");
   }

   std::ofstream report{reportPath, std::ios::binary | std::ios::trunc};
   if (!report)
      Fail("Could not create the batch recovery report.");

   std::size_t succeeded {};
   std::size_t failed {};
   std::size_t cancelled {};
   for (const auto &result : results) {
      if (result.cancelled)
         ++cancelled;
      else if (result.success)
         ++succeeded;
      else
         ++failed;
   }

   report << "MC7 Batch Recovery Report\n";
   report << "=========================\n";
   report << "Succeeded: " << succeeded << "\n";
   report << "Failed: " << failed << "\n";
   report << "Cancelled: " << cancelled << "\n";
   report << "\n";

   for (const auto &result : results) {
      report << "["
         << (result.cancelled ? "CANCELLED"
             : result.success ? "SUCCESS" : "FAILED")
         << "] " << result.input.string() << "\n";
      if (result.success) {
         report << "Output: " << result.output.string() << "\n";
         report << "Format: "
            << (result.report.encoding == 1 ? "PCM" : "IEEE float") << "\n";
         report << "Channels: " << result.report.channels << "\n";
         report << "Sample rate: " << result.report.sampleRate << " Hz\n";
         report << "Bit depth: " << result.report.bitsPerSample << "\n";
         report << "Frames: " << result.report.frames << "\n";
         report << "Data bytes: " << result.report.dataBytes << "\n";
         if (result.rawFormat) {
            report << "Raw settings assumed: yes\n";
            report << "Raw offset: "
               << result.rawFormat->dataOffset << "\n";
            report << "Raw byte order: "
               << (result.rawFormat->bigEndian
                  ? "big-endian" : "little-endian") << "\n";
         }
         report << "Post-write validation: passed\n";
         if (!result.report.repairs.empty()) {
            report << "Repairs:\n";
            for (const auto &repair : result.report.repairs)
               report << "- " << repair << "\n";
         }
      }
      else if (!result.error.empty()) {
         report << "Error: " << result.error << "\n";
      }
      report << "\n";
   }

   if (!report.good())
      Fail("Could not finish writing the batch recovery report.");
   return reportPath;
}

std::string WavRecovery::FormatRecoveryReport(
   const std::filesystem::path &original,
   const std::filesystem::path &recovered,
   const Report &report,
   const RawFormat *rawFormat)
{
   std::error_code error;
   const auto originalSize = std::filesystem::file_size(original, error);
   if (error)
      Fail("Could not read the original file size for the recovery report.");

   const auto recoveredSize = std::filesystem::file_size(recovered, error);
   if (error)
      Fail("Could not read the recovered file size for the recovery report.");

   std::ostringstream text;
   text << "MC7 Recovery Report\n";
   text << "Source file: " << original.filename().u8string() << "\n";
   text << "Source file size: " << originalSize << " bytes\n";
   text << "Recovered file: " << recovered.filename().u8string() << "\n";
   text << "Recovered file size: " << recoveredSize << " bytes\n";
   text << "Format: "
      << (report.encoding == 1 ? "PCM" : "IEEE float") << "\n";
   text << "Channels: " << report.channels << "\n";
   text << "Sample rate: " << report.sampleRate << " Hz\n";
   text << "Bit depth: " << report.bitsPerSample << "\n";
   text << "Frames: " << report.frames << "\n";
   text << "Data bytes: " << report.dataBytes << "\n";
   text << "Raw settings assumed: " << (rawFormat ? "yes" : "no") << "\n";
   if (rawFormat) {
      text << "Raw offset: " << rawFormat->dataOffset << "\n";
      text << "Raw byte order: "
         << (rawFormat->bigEndian ? "big-endian" : "little-endian") << "\n";
   }
   text << "Repairs:\n";
   if (report.repairs.empty())
      text << "- none\n";
   else
      for (const auto &repair : report.repairs)
         text << "- " << repair << "\n";
   text << "Post-write validation: passed\n";
   return text.str();
}

WavRecovery::Report WavRecovery::Inspect(
   const std::filesystem::path &input)
{
   auto source = OpenInput(input);
   if (!source)
      Fail("Could not open the original audio file.");

   return MakePlan(source.get()).report;
}

WavRecovery::Report WavRecovery::Recover(
   const std::filesystem::path &input,
   const std::filesystem::path &output,
   const ProgressCallback &progress)
{
   auto source = OpenInput(input);
   if (!source)
      Fail("Could not open the original audio file.");

   auto plan = MakePlan(source.get());
   const auto &layout = plan.layout;
   const auto copiedSize = plan.copiedSize;
   const auto outputSize = plan.outputSize;
   const auto padSize = plan.padSize;
   auto report = plan.report;

   File destination = CreateOutputExclusive(output);
   if (!destination)
      Fail("The output file could not be created. It may already exist.");

   bool completed = false;
   try {
      if (!Seek(source.get(), 0))
         Fail("Could not rewind the original audio file.");
      CopyBytes(source.get(), destination.get(), copiedSize,
                copiedSize, progress);
      if (padSize) {
         const unsigned char padding = 0;
         if (std::fwrite(&padding, 1, 1, destination.get()) != 1)
            Fail("Could not write the recovered WAV file.");
      }

      std::vector<Patch> patches;
      if (layout.rf64) {
         const auto riffSize = EncodeU64(outputSize - 8);
         const auto dataSize = EncodeU64(layout.dataSize);
         const auto sampleCount = EncodeU64(report.frames);
         const auto sizeMarker =
            EncodeU32(std::numeric_limits<std::uint32_t>::max());
         WritePatch(patches, 4, sizeMarker.data(), sizeMarker.size());
         WritePatch(patches, layout.ds64RiffSizeOffset,
                    riffSize.data(), riffSize.size());
         WritePatch(patches, layout.ds64DataSizeOffset,
                    dataSize.data(), dataSize.size());
         WritePatch(patches, layout.ds64SampleCountOffset,
                    sampleCount.data(), sampleCount.size());
         if (!layout.dataChunkSizeIsSentinel)
            WritePatch(patches, layout.dataChunkOffset + 4,
                       sizeMarker.data(), sizeMarker.size());
      }
      else {
         const auto riffSize =
            EncodeU32(static_cast<std::uint32_t>(outputSize - 8));
         WritePatch(patches, 4, riffSize.data(), riffSize.size());
      }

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
      if (layout.truncated && !layout.rf64) {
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

      const auto verified = Inspect(output);
      if (!verified.repairs.empty()
          || verified.encoding != report.encoding
          || verified.channels != report.channels
          || verified.sampleRate != report.sampleRate
          || verified.bitsPerSample != report.bitsPerSample
          || verified.frames != report.frames
          || verified.dataBytes != report.dataBytes)
         Fail("The recovered WAV failed post-write validation.");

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

WavRecovery::Report WavRecovery::InspectRaw(
   const std::filesystem::path &input, const RawFormat &format)
{
   auto source = OpenInput(input);
   if (!source)
      Fail("Could not open the original audio file.");

   return MakeRawPlan(source.get(), format).report;
}

WavRecovery::Report WavRecovery::RecoverRaw(
   const std::filesystem::path &input,
   const std::filesystem::path &output,
   const RawFormat &format,
   const ProgressCallback &progress)
{
   auto source = OpenInput(input);
   if (!source)
      Fail("Could not open the original audio file.");

   auto plan = MakeRawPlan(source.get(), format);
   File destination = CreateOutputExclusive(output);
   if (!destination)
      Fail("The output file could not be created. It may already exist.");

   bool completed = false;
   try {
      if (!Seek(source.get(), plan.dataOffset))
         Fail("Could not seek to the selected raw audio offset.");
      WriteRawWavHeader(destination.get(), plan, format);
      CopyRawAudio(
         source.get(), destination.get(), plan.report.dataBytes,
         format, plan, progress);

      if (plan.padSize) {
         const unsigned char padding = 0;
         WriteBytes(destination.get(), &padding, 1);
      }

      if (std::fflush(destination.get()) != 0)
         Fail("Could not flush the recovered WAV file to disk.");
      auto *outputFile = destination.release();
      if (std::fclose(outputFile) != 0)
         Fail("Could not close the recovered WAV file.");

      const auto verified = Inspect(output);
      if (!verified.repairs.empty()
          || verified.encoding != plan.report.encoding
          || verified.channels != plan.report.channels
          || verified.sampleRate != plan.report.sampleRate
          || verified.bitsPerSample != plan.report.bitsPerSample
          || verified.frames != plan.report.frames
          || verified.dataBytes != plan.report.dataBytes)
         Fail("The recovered WAV failed post-write validation.");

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

   return plan.report;
}

void WavRecovery::CreateRecoveryPackage(
   const std::filesystem::path &package,
   const std::filesystem::path &original,
   const std::filesystem::path &recovered,
   const std::string &reportText,
   const ProgressCallback &progress)
{
#if defined(WAV_RECOVERY_NO_LIBARCHIVE)
   (void)package;
   (void)original;
   (void)recovered;
   (void)reportText;
   (void)progress;
   Fail("MC7 packages are unavailable in this build.");
#else
   if (!std::filesystem::exists(original) || !std::filesystem::exists(recovered))
      Fail("The recovery package source files do not exist.");
   if (std::filesystem::exists(package))
      Fail("The recovery package already exists. Choose a different name.");

   auto reportPath =
      package.parent_path()
      / (package.filename().string() + ".report.tmp");
   auto destination = CreateOutputExclusive(package);
   if (!destination)
      Fail("Could not create the MC7 recovery package.");

   struct ArchiveDeleter
   {
      void operator()(struct archive *archive) const
      {
         if (archive)
            archive_write_free(archive);
      }
   };
   std::unique_ptr<struct archive, ArchiveDeleter> writer{archive_write_new()};
   if (!writer) {
      destination.reset();
      std::error_code ignored;
      std::filesystem::remove(package, ignored);
      Fail("Could not initialize the 7z recovery package.");
   }

   bool temporaryReportCreated {};
   try {
      {
         auto report = CreateOutputExclusive(reportPath);
         if (!report)
            Fail("Could not create the temporary recovery report.");
         temporaryReportCreated = true;
         if (std::fwrite(reportText.data(), 1, reportText.size(), report.get())
             != reportText.size()
             || std::fflush(report.get()) != 0)
            Fail("Could not write the temporary recovery report.");
      }

      struct Entry
      {
         std::string name;
         std::filesystem::path path;
      };
      const Entry entries[]{
         {"report.txt", reportPath},
         {"original/" + original.filename().string(), original},
         {"recovered/" + recovered.filename().string(), recovered}
      };

      std::uint64_t totalSize = reportText.size();
      totalSize += std::filesystem::file_size(original);
      totalSize += std::filesystem::file_size(recovered);
      std::uint64_t copiedSize {};
      if (progress && !progress(copiedSize, totalSize))
         throw WavRecovery::Cancelled{};

      if (archive_write_set_format_7zip(writer.get()) != ARCHIVE_OK)
         Fail("Could not configure the 7z recovery package.");
      if (archive_write_set_options(writer.get(), "compression=lzma2")
          != ARCHIVE_OK)
         Fail(archive_error_string(writer.get())
            ? archive_error_string(writer.get())
            : "Could not enable LZMA2 compression.");
      ArchiveOutput archiveOutput{destination.get()};
      if (archive_write_open(
             writer.get(), &archiveOutput, ArchiveOpen,
             ArchiveWrite, ArchiveClose) != ARCHIVE_OK)
         Fail(archive_error_string(writer.get())
            ? archive_error_string(writer.get())
            : "Could not open the 7z recovery package.");

      for (const auto &entry : entries) {
         AddArchiveFile(
            writer.get(), entry.name, entry.path,
            copiedSize, totalSize, progress);
      }

      if (archive_write_close(writer.get()) != ARCHIVE_OK)
         Fail(archive_error_string(writer.get())
            ? archive_error_string(writer.get())
            : "Could not finalize the 7z recovery package.");
      writer.reset();
      auto *outputFile = destination.release();
      if (std::fclose(outputFile) != 0)
         Fail("Could not close the MC7 recovery package.");
   }
   catch (...) {
      writer.reset();
      destination.reset();
      std::error_code ignored;
      if (temporaryReportCreated)
         std::filesystem::remove(reportPath, ignored);
      std::filesystem::remove(package, ignored);
      throw;
   }
   std::error_code ignored;
   if (temporaryReportCreated)
      std::filesystem::remove(reportPath, ignored);
#endif
}
