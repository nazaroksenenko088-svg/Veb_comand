// SPDX-License-Identifier: GPL-2.0-or-later

#include "import/WavRecovery.h"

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

void SetU32(std::vector<unsigned char> &bytes, std::size_t offset,
            std::uint32_t value)
{
   for (unsigned index = 0; index < 4; ++index)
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
   assert(ReadFile(source) == original);
}

void TestValidAudioIsCopiedUnchanged()
{
   TestDirectory temp;
   const auto source = temp.path / "valid.wav";
   const auto output = temp.path / "copy.wav";
   const auto original = MakeWav({0, 1, 2, 3});
   WriteFile(source, original);

   const auto report = WavRecovery::Recover(source, output);

   assert(report.frames == 2);
   assert(report.repairs.empty());
   assert(ReadFile(output) == original);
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

   const auto report = WavRecovery::Recover(source, output);
   const auto recovered = ReadFile(output);

   assert(report.frames == 2);
   assert(recovered.size() == original.size());
   assert(recovered[4] == recovered.size() - 8);
   assert(recovered[28] == 0x88 && recovered[29] == 0x58);
   assert(recovered[32] == 2 && recovered[33] == 0);
   assert(ReadFile(source) == original);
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

}

int main()
{
   TestTruncatedAudioIsSalvaged();
   TestValidAudioIsCopiedUnchanged();
   TestBrokenHeaderFieldsAreRepaired();
   TestMissingOddDataPaddingIsRestored();
   TestExistingOutputIsNeverOverwritten();
   TestOriginalIsNeverOverwritten();
   TestInvalidInputDoesNotCreateOutput();
}
