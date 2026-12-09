// SPDX-License-Identifier: GPL-2.0-or-later

#include "import/WavRecovery.h"

#include <archive.h>
#include <archive_entry.h>

#include <array>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <vector>

namespace {

void AppendU16(std::vector<unsigned char> &bytes, std::uint16_t value)
{
   bytes.push_back(static_cast<unsigned char>(value));
   bytes.push_back(static_cast<unsigned char>(value >> 8));
}

void AppendU32(std::vector<unsigned char> &bytes, std::uint32_t value)
{
   for (unsigned shift : {0u, 8u, 16u, 24u})
      bytes.push_back(static_cast<unsigned char>(value >> shift));
}

void AppendU64(std::vector<unsigned char> &bytes, std::uint64_t value)
{
   for (unsigned shift : {0u, 8u, 16u, 24u, 32u, 40u, 48u, 56u})
      bytes.push_back(static_cast<unsigned char>(value >> shift));
}

void SetU32(std::vector<unsigned char> &bytes, std::size_t offset,
            std::uint32_t value)
{
   for (unsigned index = 0; index < 4; ++index)
      bytes[offset + index] = static_cast<unsigned char>(value >> (index * 8));
}

void SetU64(std::vector<unsigned char> &bytes, std::size_t offset,
            std::uint64_t value)
{
   for (unsigned index = 0; index < 8; ++index)
      bytes[offset + index] = static_cast<unsigned char>(value >> (index * 8));
}

std::vector<unsigned char> MakeWav(
   const std::vector<unsigned char> &audio, std::uint16_t bitsPerSample = 16)
{
   const auto blockAlign = static_cast<std::uint16_t>(bitsPerSample / 8);
   std::vector<unsigned char> bytes;
   bytes.insert(bytes.end(), {'R', 'I', 'F', 'F'});
   AppendU32(bytes, 0);
   bytes.insert(bytes.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
   AppendU32(bytes, 16);
   AppendU16(bytes, 1);
   AppendU16(bytes, 1);
   AppendU32(bytes, 44100);
   AppendU32(bytes, 44100 * blockAlign);
   AppendU16(bytes, blockAlign);
   AppendU16(bytes, bitsPerSample);
   bytes.insert(bytes.end(), {'d', 'a', 't', 'a'});
   AppendU32(bytes, static_cast<std::uint32_t>(audio.size()));
   bytes.insert(bytes.end(), audio.begin(), audio.end());
   if (audio.size() & 1)
      bytes.push_back(0);
   SetU32(bytes, 4, static_cast<std::uint32_t>(bytes.size() - 8));
   return bytes;
}

std::vector<unsigned char> MakeRf64(
   const std::vector<unsigned char> &audio)
{
   constexpr std::uint16_t blockAlign = 2;
   std::vector<unsigned char> bytes;
   bytes.insert(bytes.end(), {'R', 'F', '6', '4'});
   AppendU32(bytes, 0xffffffff);
   bytes.insert(bytes.end(), {'W', 'A', 'V', 'E', 'd', 's', '6', '4'});
   AppendU32(bytes, 28);
   AppendU64(bytes, 0);
   AppendU64(bytes, audio.size());
   AppendU64(bytes, audio.size() / blockAlign);
   AppendU32(bytes, 0);
   bytes.insert(bytes.end(), {'f', 'm', 't', ' '});
   AppendU32(bytes, 16);
   AppendU16(bytes, 1);
   AppendU16(bytes, 1);
   AppendU32(bytes, 44100);
   AppendU32(bytes, 44100 * blockAlign);
   AppendU16(bytes, blockAlign);
   AppendU16(bytes, 16);
   bytes.insert(bytes.end(), {'d', 'a', 't', 'a'});
   AppendU32(bytes, 0xffffffff);
   bytes.insert(bytes.end(), audio.begin(), audio.end());
   if (audio.size() & 1)
      bytes.push_back(0);
   SetU64(bytes, 20, bytes.size() - 8);
   return bytes;
}

std::vector<unsigned char> ReadFile(const std::filesystem::path &path)
{
   std::ifstream input{path, std::ios::binary};
   return {
      std::istreambuf_iterator<char>{input},
      std::istreambuf_iterator<char>{}
   };
}

void WriteFile(const std::filesystem::path &path,
               const std::vector<unsigned char> &bytes)
{
   std::ofstream output{path, std::ios::binary};
   output.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
   assert(output.good());
}

struct TestDirectory
{
   std::filesystem::path path {
      std::filesystem::temp_directory_path()
         / ("audacity-wav-recovery-" + std::to_string(
            std::filesystem::file_time_type::clock::now()
               .time_since_epoch().count()))
   };

   TestDirectory() { std::filesystem::create_directory(path); }
   ~TestDirectory() { std::filesystem::remove_all(path); }
};

void TestTruncatedAudioIsSalvaged()
{
   TestDirectory temp;
   const auto source = temp.path / "truncated.wav";
   const auto output = temp.path / "recovered.wav";
   auto original = MakeWav({0, 1, 2, 3, 4, 5, 6, 7});
   original.resize(original.size() - 3);
   WriteFile(source, original);

   const auto report = WavRecovery::Recover(source, output);
   const auto recovered = ReadFile(output);

   assert(report.frames == 2);
   assert(report.dataBytes == 4);
   assert(recovered.size() == 48);
   assert(recovered[40] == 4 && recovered[41] == 0);
   assert(recovered[44] == 0 && recovered[45] == 1);
   const auto verified = WavRecovery::Inspect(output);
   assert(verified.repairs.empty());
   assert(verified.frames == report.frames);
   assert(verified.dataBytes == report.dataBytes);
   assert(ReadFile(source) == original);
}

void TestValidAudioIsCopiedUnchanged()
{
   TestDirectory temp;
   const auto source = temp.path / "valid.wav";
   const auto output = temp.path / "copy.wav";
   const auto original = MakeWav({0, 1, 2, 3});
   WriteFile(source, original);

   const auto inspection = WavRecovery::Inspect(source);
   assert(inspection.encoding == 1);
   assert(inspection.channels == 1);
   assert(inspection.sampleRate == 44100);
   assert(inspection.bitsPerSample == 16);
   assert(inspection.frames == 2);
   assert(inspection.repairs.empty());
   assert(ReadFile(source) == original);

   const auto report = WavRecovery::Recover(source, output);

   assert(report.frames == 2);
   assert(report.repairs.empty());
   assert(ReadFile(output) == original);
   assert(ReadFile(source) == original);
}

void TestProgressReportsCopiedBytes()
{
   TestDirectory temp;
   const auto source = temp.path / "large.wav";
   const auto output = temp.path / "copy.wav";
   const std::vector<unsigned char> audio(2 * 1024 * 1024, 0x7f);
   WriteFile(source, MakeWav(audio));

   std::uint64_t previousCopied {};
   std::uint64_t reportedTotal {};
   const auto report = WavRecovery::Recover(
      source, output,
      [&previousCopied, &reportedTotal](std::uint64_t copied,
                                        std::uint64_t total) {
         assert(copied >= previousCopied);
         assert(copied <= total);
         previousCopied = copied;
         reportedTotal = total;
         return true;
      });

   assert(previousCopied == reportedTotal);
   assert(reportedTotal == ReadFile(source).size());
   assert(report.frames == audio.size() / 2);
   assert(ReadFile(output) == ReadFile(source));
}

void TestCancellationRemovesIncompleteCopy()
{
   TestDirectory temp;
   const auto source = temp.path / "large.wav";
   const auto output = temp.path / "cancelled.wav";
   const auto original = MakeWav(
      std::vector<unsigned char>(2 * 1024 * 1024, 0x7f));
   WriteFile(source, original);

   unsigned progressCalls {};
   bool cancelled = false;
   try {
      WavRecovery::Recover(
         source, output,
         [&progressCalls](std::uint64_t copied, std::uint64_t) {
            ++progressCalls;
            return copied == 0;
         });
   }
   catch (const WavRecovery::Cancelled &) {
      cancelled = true;
   }

   assert(cancelled);
   assert(progressCalls >= 2);
   assert(!std::filesystem::exists(output));
   assert(ReadFile(source) == original);
}

void TestBrokenHeaderFieldsAreRepaired()
{
   TestDirectory temp;
   const auto source = temp.path / "bad-header.wav";
   const auto output = temp.path / "recovered.wav";
   auto original = MakeWav({0, 1, 2, 3});
   SetU32(original, 4, 0xffffffff);
   SetU32(original, 28, 1);
   original[32] = 1;
   original[33] = 0;
   WriteFile(source, original);

   const auto inspection = WavRecovery::Inspect(source);
   assert(inspection.repairs.size() == 3);
   assert(inspection.repairs[0] == "Corrected the WAV block alignment.");
   assert(inspection.repairs[1] == "Corrected the WAV byte rate.");
   assert(inspection.repairs[2] == "Corrected the RIFF file size.");
   assert(ReadFile(source) == original);

   const auto report = WavRecovery::Recover(source, output);
   const auto recovered = ReadFile(output);

   assert(report.frames == 2);
   assert(recovered.size() == original.size());
   assert(recovered[4] == recovered.size() - 8);
   assert(recovered[28] == 0x88 && recovered[29] == 0x58);
   assert(recovered[32] == 2 && recovered[33] == 0);
   const auto verified = WavRecovery::Inspect(output);
   assert(verified.repairs.empty());
   assert(verified.frames == report.frames);
   assert(ReadFile(source) == original);
}

void TestRf64HeaderFieldsAreRepaired()
{
   TestDirectory temp;
   const auto source = temp.path / "broken-rf64.wav";
   const auto output = temp.path / "recovered-rf64.wav";
   auto original = MakeRf64({0, 1, 2, 3});
   SetU64(original, 20, 1);
   SetU64(original, 28, 6);
   SetU64(original, 36, 1);
   SetU32(original, 76, 4);
   WriteFile(source, original);

   const auto inspection = WavRecovery::Inspect(source);
   assert(inspection.frames == 2);
   assert(inspection.dataBytes == 4);
   assert(inspection.repairs.size() == 5);

   const auto report = WavRecovery::Recover(source, output);
   const auto recovered = ReadFile(output);
   assert(report.frames == 2);
   assert(recovered[0] == 'R' && recovered[1] == 'F');
   assert(recovered[76] == 0xff && recovered[77] == 0xff
          && recovered[78] == 0xff && recovered[79] == 0xff);
   const auto verified = WavRecovery::Inspect(output);
   assert(verified.repairs.empty());
   assert(verified.frames == report.frames);
   assert(verified.dataBytes == report.dataBytes);
   assert(ReadFile(source) == original);

}

void TestRf64ExtendedChunkUsesDs64Table()
{
   TestDirectory temp;
   const auto source = temp.path / "rf64-table.wav";
   const auto output = temp.path / "recovered-rf64-table.wav";
   auto original = MakeRf64({0, 1});
   SetU32(original, 16, 40);
   SetU32(original, 44, 1);
   std::vector<unsigned char> tableEntry{'J', 'U', 'N', 'K'};
   AppendU64(tableEntry, 4);
   original.insert(original.begin() + 48,
                   tableEntry.begin(), tableEntry.end());
   const std::vector<unsigned char> junkChunk{
      'J', 'U', 'N', 'K', 0xff, 0xff, 0xff, 0xff, 1, 2, 3, 4
   };
   original.insert(original.begin() + 60,
                   junkChunk.begin(), junkChunk.end());
   SetU64(original, 20, original.size() - 8);
   WriteFile(source, original);

   const auto report = WavRecovery::Recover(source, output);
   assert(report.frames == 1);
   assert(report.repairs.empty());
   assert(ReadFile(output) == original);
}

void TestRf64FilesLargerThanFourGiBCanBeInspected()
{
   TestDirectory temp;
   const auto source = temp.path / "large-rf64.wav";
   const auto output = temp.path / "cancelled.wav";
   constexpr std::uint64_t dataBytes =
      static_cast<std::uint64_t>(0xffffffff) + 3;
   auto header = MakeRf64({});
   SetU64(header, 20, 72 + dataBytes);
   SetU64(header, 28, dataBytes);
   SetU64(header, 36, dataBytes / 2);

   {
      std::ofstream file{source, std::ios::binary};
      file.write(reinterpret_cast<const char *>(header.data()), header.size());
      file.seekp(static_cast<std::streamoff>(header.size() + dataBytes - 1));
      file.put('\0');
      assert(file.good());
   }
   assert(std::filesystem::file_size(source) > 0xffffffff);

   const auto report = WavRecovery::Inspect(source);
   assert(report.dataBytes == dataBytes);
   assert(report.frames == dataBytes / 2);
   assert(report.repairs.empty());

   bool reportedLargeTotal = false;
   bool cancelled = false;
   try {
      WavRecovery::Recover(
         source, output,
         [&reportedLargeTotal](std::uint64_t copied, std::uint64_t total) {
            assert(copied == 0);
            reportedLargeTotal = total > 0xffffffff;
            return false;
         });
   }
   catch (const WavRecovery::Cancelled &) {
      cancelled = true;
   }
   assert(reportedLargeTotal);
   assert(cancelled);
   assert(!std::filesystem::exists(output));
}

void TestMissingOddDataPaddingIsRestored()
{
   TestDirectory temp;
   const auto source = temp.path / "missing-pad.wav";
   const auto output = temp.path / "recovered.wav";
   auto original = MakeWav({0x81}, 8);
   original.pop_back();
   WriteFile(source, original);

   const auto report = WavRecovery::Recover(source, output);

   assert(report.frames == 1);
   assert(ReadFile(output).size() == original.size() + 1);
   assert(ReadFile(output).back() == 0);
}

void TestExistingOutputIsNeverOverwritten()
{
   TestDirectory temp;
   const auto source = temp.path / "source.wav";
   const auto output = temp.path / "recovered.wav";
   WriteFile(source, MakeWav({0, 1}));
   WriteFile(output, {9, 8, 7});

   bool failed = false;
   try {
      WavRecovery::Recover(source, output);
   }
   catch (const WavRecovery::Error &) {
      failed = true;
   }

   assert(failed);
   assert(ReadFile(output) == std::vector<unsigned char>({9, 8, 7}));
}

void TestOriginalIsNeverOverwritten()
{
   TestDirectory temp;
   const auto source = temp.path / "source.wav";
   const auto original = MakeWav({0, 1});
   WriteFile(source, original);

   bool failed = false;
   try {
      WavRecovery::Recover(source, source);
   }
   catch (const WavRecovery::Error &) {
      failed = true;
   }

   assert(failed);
   assert(ReadFile(source) == original);
}

void TestInvalidInputDoesNotCreateOutput()
{
   TestDirectory temp;
   const auto source = temp.path / "not-wav.wav";
   const auto output = temp.path / "recovered.wav";
   WriteFile(source, {'n', 'o', 't', ' ', 'w', 'a', 'v'});

   bool failed = false;
   try {
      WavRecovery::Recover(source, output);
   }
   catch (const WavRecovery::Error &) {
      failed = true;
   }

   assert(failed);
   assert(!std::filesystem::exists(output));
}

void TestHeaderlessRawAudioCanBeWrapped()
{
   TestDirectory temp;
   const auto source = temp.path / "headerless.raw";
   const auto output = temp.path / "recovered.wav";
   const std::vector<unsigned char> original{
      'x', 'x', 0x34, 0x12, 0x78, 0x56, 0xff
   };
   WriteFile(source, original);

   WavRecovery::RawFormat format;
   format.dataOffset = 2;
   const auto inspection = WavRecovery::InspectRaw(source, format);
   assert(inspection.encoding == 1);
   assert(inspection.channels == 1);
   assert(inspection.sampleRate == 44100);
   assert(inspection.bitsPerSample == 16);
   assert(inspection.frames == 2);
   assert(inspection.dataBytes == 4);
   assert(inspection.repairs.size() == 2);

   const auto report = WavRecovery::RecoverRaw(source, output, format);
   const auto recovered = ReadFile(output);
   assert(report.frames == 2);
   assert(recovered[0] == 'R' && recovered[1] == 'I');
   assert(recovered[44] == 0x34 && recovered[45] == 0x12);
   assert(recovered[46] == 0x78 && recovered[47] == 0x56);
   const auto verified = WavRecovery::Inspect(output);
   assert(verified.repairs.empty());
   assert(verified.frames == report.frames);
   assert(verified.dataBytes == report.dataBytes);
   assert(ReadFile(source) == original);

   const auto text = WavRecovery::FormatRecoveryReport(
      source, output, report, &format);
   assert(text.find("Source file: headerless.raw") != std::string::npos);
   assert(text.find("Recovered file: recovered.wav") != std::string::npos);
   assert(text.find("Source file size: 7 bytes") != std::string::npos);
   assert(text.find("Recovered file size: 48 bytes") != std::string::npos);
   assert(text.find("Raw settings assumed: yes") != std::string::npos);
   assert(text.find("Raw offset: 2") != std::string::npos);
}

void TestBigEndianRawAudioIsConverted()
{
   TestDirectory temp;
   const auto source = temp.path / "big-endian.raw";
   const auto output = temp.path / "little-endian.wav";
   WriteFile(source, {0x12, 0x34, 0xab, 0xcd});

   WavRecovery::RawFormat format;
   format.bigEndian = true;
   const auto report = WavRecovery::RecoverRaw(source, output, format);
   const auto recovered = ReadFile(output);
   assert(report.repairs.size() == 2);
   assert(recovered[44] == 0x34 && recovered[45] == 0x12);
   assert(recovered[46] == 0xcd && recovered[47] == 0xab);
   const auto verified = WavRecovery::Inspect(output);
   assert(verified.repairs.empty());
}

void TestRawOddLengthDataGetsWavePadding()
{
   TestDirectory temp;
   const auto source = temp.path / "unsigned-8bit.raw";
   const auto output = temp.path / "padded.wav";
   WriteFile(source, {0x80});

   WavRecovery::RawFormat format;
   format.bitsPerSample = 8;
   const auto report = WavRecovery::RecoverRaw(source, output, format);
   const auto recovered = ReadFile(output);
   assert(report.frames == 1);
   assert(recovered.size() == 46);
   assert(recovered[44] == 0x80);
   assert(recovered[45] == 0);
   assert(WavRecovery::Inspect(output).repairs.empty());
}

void TestRecoveryPackageIsReadable7zArchive()
{
   TestDirectory temp;
   const auto original = temp.path / "source.wav";
   const auto recovered = temp.path / "recovered.wav";
   const auto package = temp.path / "case.mc7";
   WriteFile(original, MakeWav({0, 1, 2, 3}));
   WriteFile(recovered, MakeWav({0, 1, 2, 3}));

   const auto text = WavRecovery::FormatRecoveryReport(
      original, recovered, WavRecovery::Inspect(recovered), nullptr);
   WavRecovery::CreateRecoveryPackage(
      package, original, recovered, text);

   const auto bytes = ReadFile(package);
   assert(bytes.size() > 100);
   assert(bytes[0] == '7' && bytes[1] == 'z');
   assert(bytes[2] == 0xbc && bytes[3] == 0xaf);
   assert(bytes[4] == 0x27 && bytes[5] == 0x1c);

   bool hasReport {};
   bool hasOriginal {};
   bool hasRecovered {};
   std::string reportText;
   auto *archive = archive_read_new();
   assert(archive);
   assert(archive_read_support_format_7zip(archive) == ARCHIVE_OK);
   assert(archive_read_open_filename(
             archive, package.string().c_str(), 10240) == ARCHIVE_OK);
   archive_entry *entry {};
   while (archive_read_next_header(archive, &entry) == ARCHIVE_OK) {
      const std::string name{archive_entry_pathname(entry)};
      hasReport = hasReport || name == "report.txt";
      hasOriginal = hasOriginal || name == "original/source.wav";
      hasRecovered = hasRecovered
         || name == "recovered/recovered.wav";
      if (name == "report.txt") {
         std::array<char, 128> buffer{};
         la_ssize_t bytes {};
         while ((bytes = archive_read_data(
                    archive, buffer.data(), buffer.size())) > 0)
            reportText.append(buffer.data(), static_cast<std::size_t>(bytes));
      }
      else
         archive_read_data_skip(archive);
   }
   assert(archive_read_close(archive) == ARCHIVE_OK);
   archive_read_free(archive);
   assert(hasReport);
   assert(hasOriginal);
   assert(hasRecovered);
   assert(reportText.find("Source file: source.wav") != std::string::npos);
   assert(reportText.find("Source file size: 48 bytes") != std::string::npos);
   assert(reportText.find("Recovered file size: 48 bytes") != std::string::npos);
   assert(reportText.find("Raw settings assumed: no") != std::string::npos);
   assert(reportText.find("Post-write validation: passed") != std::string::npos);
   assert(std::filesystem::exists(package));
}

void TestMultipleDataChunksBecomeSeparateFragments()
{
   TestDirectory temp;
   const auto source = temp.path / "multi-chunk.wav";
   const auto directory = temp.path / "fragments";

   std::vector<unsigned char> original;
   original.insert(original.end(), {'R', 'I', 'F', 'F'});
   AppendU32(original, 0);
   original.insert(original.end(), {'W', 'A', 'V', 'E'});
   original.insert(original.end(), {'f', 'm', 't', ' '});
   AppendU32(original, 16);
   AppendU16(original, 1);
   AppendU16(original, 1);
   AppendU32(original, 44100);
   AppendU32(original, 88200);
   AppendU16(original, 2);
   AppendU16(original, 16);
   original.insert(original.end(), {'d', 'a', 't', 'a'});
   AppendU32(original, 4);
   original.insert(original.end(), {0, 1, 2, 3});
   original.insert(original.end(), {'d', 'a', 't', 'a'});
   AppendU32(original, 6);
   original.insert(original.end(), {4, 5, 6, 7, 8, 9});
   SetU32(original, 4, static_cast<std::uint32_t>(original.size() - 8));
   WriteFile(source, original);

   const auto report = WavRecovery::InspectFragments(source);
   assert(report.encoding == 1);
   assert(report.channels == 1);
   assert(report.sampleRate == 44100);
   assert(report.bitsPerSample == 16);
   assert(report.fragments.size() == 2);
   assert(report.fragments[0].frameCount == 2);
   assert(report.fragments[1].frameCount == 3);

   const auto outputs = WavRecovery::RecoverFragments(
      source, directory, "recording");
   assert(outputs.size() == 2);
   assert(outputs[0].filename().string() == "recording_fragment_01.wav");
   assert(outputs[1].filename().string() == "recording_fragment_02.wav");

   const auto first = ReadFile(outputs[0]);
   const auto second = ReadFile(outputs[1]);
   assert(first.size() == 48);
   assert(second.size() == 50);
   assert(WavRecovery::Inspect(outputs[0]).frames == 2);
   assert(WavRecovery::Inspect(outputs[1]).frames == 3);
}

void TestBatchRecoveryCreatesSeparateCopies()
{
   TestDirectory temp;
   const auto first = temp.path / "first.wav";
   const auto second = temp.path / "second.wav";
   const auto invalid = temp.path / "invalid.wav";
   const auto directory = temp.path / "batch";
   WriteFile(first, MakeWav({0, 1, 2, 3}));
   WriteFile(second, MakeWav({4, 5, 6, 7}));
   WriteFile(invalid, {'n', 'o', 't', '-', 'w', 'a', 'v'});

   const auto results = WavRecovery::RecoverBatch(
      {first, second, invalid}, directory);

   assert(results.size() == 3);
   assert(results[0].success);
   assert(results[1].success);
   assert(!results[2].success);
   assert(results[0].output.filename() == "first_recovered.wav");
   assert(results[1].output.filename() == "second_recovered.wav");
   assert(std::filesystem::exists(results[0].output));
   assert(std::filesystem::exists(results[1].output));
   assert(!std::filesystem::exists(results[2].output));
   assert(WavRecovery::Inspect(results[0].output).frames == 2);
   assert(WavRecovery::Inspect(results[1].output).frames == 2);
   assert(!results[2].error.empty());
}

void TestRawBatchRecoveryUsesSharedFormatAndReportsFailures()
{
   TestDirectory temp;
   const auto first = temp.path / "first.raw";
   const auto invalid = temp.path / "invalid.raw";
   const auto directory = temp.path / "raw-batch";
   WriteFile(first, {0xee, 0x34, 0x12, 0xff});
   WriteFile(invalid, {0x00});

   WavRecovery::RawFormat format;
   format.sampleRate = 22050;
   format.dataOffset = 1;
   const auto results = WavRecovery::RecoverRawBatch(
      {first, invalid}, directory, format);

   assert(results.size() == 2);
   assert(results[0].success);
   assert(results[0].rawFormat);
   assert(results[0].rawFormat->sampleRate == format.sampleRate);
   assert(results[0].report.frames == 1);
   assert(results[0].output.filename() == "first_recovered.wav");
   assert(WavRecovery::Inspect(results[0].output).sampleRate == 22050);
   assert(!results[1].success);
   assert(results[1].rawFormat);
   assert(!results[1].error.empty());
   assert(!std::filesystem::exists(results[1].output));

   const auto reportPath = WavRecovery::WriteBatchReport(directory, results);
   std::ifstream input{reportPath, std::ios::binary};
   const std::string reportText{
      std::istreambuf_iterator<char>{input},
      std::istreambuf_iterator<char>{}};
   assert(reportText.find("Raw settings assumed: yes") != std::string::npos);
   assert(reportText.find("Raw offset: 1") != std::string::npos);
   assert(reportText.find("[FAILED]") != std::string::npos);
}

void TestBatchRecoveryWritesTextReport()
{
   TestDirectory temp;
   const auto source = temp.path / "report-source.wav";
   const auto directory = temp.path / "report-batch";
   WriteFile(source, MakeWav({0, 1, 2, 3}));

   const auto results = WavRecovery::RecoverBatch(
      {source}, directory);
   assert(results.size() == 1);
   const auto report = WavRecovery::WriteBatchReport(directory, results);
   assert(report.filename() == "batch_recovery_report.txt");
   assert(std::filesystem::exists(report));

   std::ifstream input{report, std::ios::binary};
   const std::string reportText{
      std::istreambuf_iterator<char>{input},
      std::istreambuf_iterator<char>{}};
   assert(reportText.find("Succeeded: 1") != std::string::npos);
   assert(reportText.find("[SUCCESS]") != std::string::npos);
   assert(reportText.find("Post-write validation: passed") != std::string::npos);

   const auto second = WavRecovery::WriteBatchReport(directory, results);
   assert(second.filename() == "batch_recovery_report_2.txt");
   assert(std::filesystem::exists(second));
}

}

int main()
{
   TestTruncatedAudioIsSalvaged();
   TestValidAudioIsCopiedUnchanged();
   TestProgressReportsCopiedBytes();
   TestCancellationRemovesIncompleteCopy();
   TestBrokenHeaderFieldsAreRepaired();
   TestRf64HeaderFieldsAreRepaired();
   TestRf64ExtendedChunkUsesDs64Table();
   TestRf64FilesLargerThanFourGiBCanBeInspected();
   TestMissingOddDataPaddingIsRestored();
   TestExistingOutputIsNeverOverwritten();
   TestOriginalIsNeverOverwritten();
   TestInvalidInputDoesNotCreateOutput();
   TestHeaderlessRawAudioCanBeWrapped();
   TestBigEndianRawAudioIsConverted();
   TestRawOddLengthDataGetsWavePadding();
   TestRecoveryPackageIsReadable7zArchive();
   TestMultipleDataChunksBecomeSeparateFragments();
   TestBatchRecoveryCreatesSeparateCopies();
   TestRawBatchRecoveryUsesSharedFormatAndReportsFailures();
   TestBatchRecoveryWritesTextReport();
}
