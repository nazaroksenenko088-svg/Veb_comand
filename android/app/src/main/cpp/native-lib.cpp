// SPDX-License-Identifier: GPL-2.0-or-later

#include "import/WavRecovery.h"

#include <jni.h>

#include <sstream>
#include <string>

namespace {

std::string ToString(JNIEnv *env, jstring value)
{
   if (!value)
      throw WavRecovery::Error{"A file path is required."};

   const auto *characters = env->GetStringUTFChars(value, nullptr);
   if (!characters)
      throw WavRecovery::Error{"Could not read the file path."};
   std::string result{characters};
   env->ReleaseStringUTFChars(value, characters);
   return result;
}

jstring ToJavaString(JNIEnv *env, const std::string &value)
{
   return env->NewStringUTF(value.c_str());
}

void ThrowJavaException(JNIEnv *env, const std::exception &error)
{
   const auto exception = env->FindClass("java/lang/IllegalArgumentException");
   if (exception)
      env->ThrowNew(exception, error.what());
}

std::string Describe(const WavRecovery::Report &report)
{
   std::ostringstream result;
   result << (report.encoding == 1 ? "PCM" : "IEEE float")
      << ", " << report.channels << " channel(s), "
      << report.sampleRate << " Hz, " << report.bitsPerSample << "-bit, "
      << report.frames << " frames";
   if (!report.repairs.empty()) {
      result << "\n\n";
      for (const auto &repair : report.repairs)
         result << "- " << repair << "\n";
   }
   return result.str();
}

WavRecovery::RawFormat MakeRawFormat(
   jint encoding, jint channels, jint sampleRate, jint bitsPerSample,
   jlong offset, jboolean bigEndian)
{
   if ((encoding != 1 && encoding != 3)
       || channels < 1 || channels > 32
       || sampleRate < 1 || offset < 0
       || bitsPerSample < 1 || bitsPerSample > 64)
      throw WavRecovery::Error{"The raw audio settings are invalid."};

   WavRecovery::RawFormat format;
   format.encoding = static_cast<std::uint16_t>(encoding);
   format.channels = static_cast<std::uint16_t>(channels);
   format.sampleRate = static_cast<std::uint32_t>(sampleRate);
   format.bitsPerSample = static_cast<std::uint16_t>(bitsPerSample);
   format.dataOffset = static_cast<std::uint64_t>(offset);
   format.bigEndian = bigEndian == JNI_TRUE;
   return format;
}

}

extern "C" JNIEXPORT jstring JNICALL
Java_org_vebcomand_recovery_MainActivity_inspectWav(
   JNIEnv *env, jobject, jstring input)
{
   try {
      return ToJavaString(env, Describe(
         WavRecovery::Inspect(ToString(env, input))));
   }
   catch (const std::exception &error) {
      ThrowJavaException(env, error);
      return nullptr;
   }
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_vebcomand_recovery_MainActivity_recoverWav(
   JNIEnv *env, jobject, jstring input, jstring output)
{
   try {
      const auto report = WavRecovery::Recover(
         ToString(env, input), ToString(env, output));
      return ToJavaString(env, Describe(report));
   }
   catch (const std::exception &error) {
      ThrowJavaException(env, error);
      return nullptr;
   }
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_vebcomand_recovery_MainActivity_inspectRaw(
   JNIEnv *env, jobject, jstring input, jint encoding, jint channels,
   jint sampleRate, jint bitsPerSample, jlong offset, jboolean bigEndian)
{
   try {
      const auto format = MakeRawFormat(
         encoding, channels, sampleRate, bitsPerSample, offset, bigEndian);
      return ToJavaString(env, Describe(
         WavRecovery::InspectRaw(ToString(env, input), format)));
   }
   catch (const std::exception &error) {
      ThrowJavaException(env, error);
      return nullptr;
   }
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_vebcomand_recovery_MainActivity_recoverRaw(
   JNIEnv *env, jobject, jstring input, jstring output, jint encoding,
   jint channels, jint sampleRate, jint bitsPerSample, jlong offset,
   jboolean bigEndian)
{
   try {
      const auto format = MakeRawFormat(
         encoding, channels, sampleRate, bitsPerSample, offset, bigEndian);
      const auto report = WavRecovery::RecoverRaw(
         ToString(env, input), ToString(env, output), format);
      return ToJavaString(env, Describe(report));
   }
   catch (const std::exception &error) {
      ThrowJavaException(env, error);
      return nullptr;
   }
}
