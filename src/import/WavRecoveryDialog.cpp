// SPDX-License-Identifier: GPL-2.0-or-later

#include "WavRecoveryDialog.h"

#include "AudacityMessageBox.h"
#include "AudioIO.h"
#include "FileFormats.h"
#include "FileNames.h"
#include "ImportUtils.h"
#include "MemoryX.h"
#include "ProgressDialog.h"
#include "../ProjectFileManager.h"
#include "Project.h"
#include "ProjectAudioIO.h"
#include "SelectFile.h"
#include "TransportUtilities.h"
#include "WavRecovery.h"
#include "WaveTrack.h"
#include "wxPanelWrapper.h"

#include <wx/button.h>
#include <wx/choice.h>
#include <wx/dirdlg.h>
#include <wx/filedlg.h>
#include <wx/file.h>
#include <wx/filename.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

#include <exception>
#include <filesystem>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <optional>
#include <thread>
#include <vector>

namespace {

constexpr wxWindowID RecoverButtonId = wxID_HIGHEST + 17;
constexpr wxWindowID PreviewButtonId = wxID_HIGHEST + 18;

int RawSndFileSubtype(const WavRecovery::RawFormat &format)
{
   if (format.encoding == 1) {
      switch (format.bitsPerSample) {
      case 8: return SF_FORMAT_PCM_U8;
      case 16: return SF_FORMAT_PCM_16;
      case 24: return SF_FORMAT_PCM_24;
      case 32: return SF_FORMAT_PCM_32;
      }
   }
   else if (format.encoding == 3) {
      switch (format.bitsPerSample) {
      case 32: return SF_FORMAT_FLOAT;
      case 64: return SF_FORMAT_DOUBLE;
      }
   }
   throw WavRecovery::Error{"The selected raw audio format is not supported."};
}

bool PlayAudioPreview(AudacityProject &project, const wxString &fileName,
                      const WavRecovery::Report &report,
                      const WavRecovery::RawFormat *rawFormat,
                      double startSeconds, double durationSeconds)
{
   auto gAudioIO = AudioIO::Get();
   if (!gAudioIO || gAudioIO->IsBusy())
      throw WavRecovery::Error{
         "Audio playback is already in use or unavailable."};

   const auto fileDuration =
      static_cast<double>(report.frames) / report.sampleRate;
   if (!std::isfinite(startSeconds) || !std::isfinite(durationSeconds)
       || startSeconds < 0.0 || durationSeconds <= 0.0
       || startSeconds >= fileDuration)
      throw WavRecovery::Error{"Choose a valid preview range."};
   const auto actualDuration =
      std::min(durationSeconds, fileDuration - startSeconds);

   wxFile input;
   if (!input.Open(fileName, wxFile::read))
      throw WavRecovery::Error{"Could not open the audio file for preview."};

   SF_INFO info {};
   if (rawFormat) {
      info.channels = report.channels;
      info.samplerate = static_cast<int>(report.sampleRate);
      info.format = SF_FORMAT_RAW
         | (rawFormat->bigEndian ? SF_ENDIAN_BIG : SF_ENDIAN_LITTLE)
         | RawSndFileSubtype(*rawFormat);
   }
   SFFile sndFile;
   sndFile.reset(SFCall<SNDFILE*>(
      sf_open_fd, input.fd(), SFM_READ, &info, FALSE));
   if (!sndFile)
      throw WavRecovery::Error{"Could not decode the audio for preview."};

   if (info.frames < 0
       || (!rawFormat
           && static_cast<std::uint64_t>(info.frames) != report.frames)
       || info.channels != report.channels
       || info.samplerate != static_cast<int>(report.sampleRate))
      throw WavRecovery::Error{
         "The audio format changed after it was inspected."};

   if (rawFormat) {
      auto offset = static_cast<sf_count_t>(rawFormat->dataOffset);
      if (sf_command(
             sndFile.get(), SFC_SET_RAW_START_OFFSET,
             &offset, sizeof(offset)) != 0
          || SFCall<sf_count_t>(sf_seek, sndFile.get(), 0, SEEK_SET) != 0)
         throw WavRecovery::Error{
            "Could not seek to the selected raw audio offset."};
   }

   const auto startFrame = static_cast<sf_count_t>(
      std::floor(startSeconds * report.sampleRate));
   const auto requestedFrames = static_cast<sf_count_t>(
      std::ceil(actualDuration * report.sampleRate));
   const auto framesToRead = std::min<sf_count_t>(
      requestedFrames,
      static_cast<sf_count_t>(report.frames) - startFrame);
   if (framesToRead <= 0
       || SFCall<sf_count_t>(sf_seek, sndFile.get(), startFrame, SEEK_SET)
          != startFrame)
      throw WavRecovery::Error{"Could not seek to the selected preview range."};

   auto previewTracks = WaveTrackFactory::Get(project).CreateMany(
      report.channels, floatSample, report.sampleRate);
   const auto maxBlockSize = static_cast<sf_count_t>(
      (*previewTracks->Any<WaveTrack>().begin())->GetMaxBlockSize());
   std::vector<float> interleaved(
      static_cast<std::size_t>(maxBlockSize) * report.channels);
   std::vector<float> channelSamples(static_cast<std::size_t>(maxBlockSize));

   bool cancelled = false;
   sf_count_t framesRead {};
   {
      ProgressDialog progress{
         XO("Preparing audio preview"),
         XO("Reading the selected audio range...")};
      while (framesRead < framesToRead) {
         const auto blockSize = std::min(maxBlockSize, framesToRead - framesRead);
         const auto count = SFCall<sf_count_t>(
            sf_readf_float, sndFile.get(), interleaved.data(), blockSize);
         if (count < 0)
            throw WavRecovery::Error{"Could not read the selected preview range."};
         if (count == 0)
            break;

         std::size_t channelIndex {};
         ImportUtils::ForEachChannel(
            *previewTracks, [&](WaveChannel &channel) {
               for (sf_count_t frame = 0; frame < count; ++frame) {
                  channelSamples[static_cast<std::size_t>(frame)] =
                     interleaved[
                        static_cast<std::size_t>(frame) * report.channels
                        + channelIndex];
               }
               channel.AppendBuffer(
                  reinterpret_cast<constSamplePtr>(channelSamples.data()),
                  floatSample,
                  static_cast<std::size_t>(count), 1, floatSample);
               ++channelIndex;
            });
         framesRead += count;

         if (progress.Update(
                static_cast<double>(framesRead),
                static_cast<double>(framesToRead))
             != ProgressResult::Success) {
            cancelled = true;
            break;
         }
      }
   }

   if (cancelled)
      return false;
   if (framesRead == 0)
      throw WavRecovery::Error{"No audio frames were available to preview."};
   if (sndFile.close() != 0)
      throw WavRecovery::Error{"Could not close the preview audio file."};

   for (const auto track : previewTracks->Any<WaveTrack>())
      track->Flush();

   TransportSequences sequences = MakeTransportTracks(*previewTracks, false);
   const auto previewDuration =
      static_cast<double>(framesRead) / report.sampleRate;
   auto options = ProjectAudioIO::GetDefaultOptions(project);
   const auto token = gAudioIO->StartStream(
      sequences, 0.0, previewDuration, previewDuration, options);
   if (!token)
      throw WavRecovery::Error{"Could not start audio playback."};

   auto stopStream = finally([&] {
      gAudioIO->StopStream();
      while (gAudioIO->IsBusy())
         std::this_thread::sleep_for(std::chrono::milliseconds{50});
   });

   {
      ProgressDialog progress{
         XO("Previewing recovered audio"),
         XO("Playing the selected range..."),
         pdlgHideCancelButton};
      auto result = ProgressResult::Success;
      while (gAudioIO->IsStreamActive(token)
             && result == ProgressResult::Success) {
         std::this_thread::sleep_for(std::chrono::milliseconds{100});
         result = progress.Update(
            gAudioIO->GetStreamTime(), previewDuration);
      }
   }
   return true;
}

class WavRecoveryPreviewDialog final : public wxDialogWrapper
{
public:
   using PreviewHandler = std::function<bool(double, double)>;

   WavRecoveryPreviewDialog(wxWindow *parent, double fileDuration,
                            PreviewHandler preview)
      : wxDialogWrapper(
         parent, wxID_ANY, XO("Preview recovered WAV"),
         wxDefaultPosition, wxDefaultSize,
         wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER),
        mPreview{std::move(preview)}
   {
      SetName();

      auto *root = new wxBoxSizer{wxVERTICAL};
      auto *description = new wxStaticText{
         this, wxID_ANY,
         XO("Choose a start time and duration to preview. Previewing does not "
            "add audio to the project.").Translation()};
      description->Wrap(460);
      root->Add(description, 0, wxALL | wxEXPAND, 16);

      auto *range = new wxFlexGridSizer{2, 8, 8};
      range->Add(
         new wxStaticText{
            this, wxID_ANY, XO("Start time (seconds)").Translation()},
         0, wxALIGN_CENTER_VERTICAL);
      mStart = new wxTextCtrl{
         this, wxID_ANY, wxT("0"), wxDefaultPosition, wxSize{120, -1}};
      range->Add(mStart);
      range->Add(
         new wxStaticText{
            this, wxID_ANY, XO("Duration (seconds)").Translation()},
         0, wxALIGN_CENTER_VERTICAL);
      mDuration = new wxTextCtrl{
         this, wxID_ANY,
         wxString::Format(wxT("%.2f"), std::min(30.0, fileDuration)),
         wxDefaultPosition, wxSize{120, -1}};
      range->Add(mDuration);
      root->Add(range, 0, wxLEFT | wxRIGHT | wxBOTTOM, 16);

      mStatus = new wxStaticText{this, wxID_ANY, wxEmptyString};
      mStatus->Wrap(460);
      root->Add(mStatus, 0, wxLEFT | wxRIGHT | wxBOTTOM | wxEXPAND, 16);

      auto *buttons = new wxBoxSizer{wxHORIZONTAL};
      auto *close = new wxButton{this, wxID_CANCEL, XO("Close").Translation()};
      auto *import = new wxButton{
         this, wxID_OK, XO("Import into project").Translation()};
      auto *play = new wxButton{
         this, PreviewButtonId, XO("Preview selection").Translation()};
      buttons->Add(close, 0, wxRIGHT, 8);
      buttons->AddStretchSpacer();
      buttons->Add(import, 0, wxRIGHT, 8);
      buttons->Add(play, 0);
      root->Add(buttons, 0, wxALL | wxEXPAND, 16);

      play->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { Play(); });
      import->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
         EndModal(wxID_OK);
      });

      SetSizerAndFit(root);
      SetMinSize(wxSize{500, GetSize().GetHeight()});
      CentreOnParent();
   }

private:
   void Play()
   {
      double start {};
      double duration {};
      if (!mStart->GetValue().ToDouble(&start)
          || !mDuration->GetValue().ToDouble(&duration)
          || !std::isfinite(start) || !std::isfinite(duration)
          || start < 0.0 || duration <= 0.0) {
         mStatus->SetLabel(
            XO("Enter a non-negative start time and a positive duration.")
               .Translation());
         return;
      }

      try {
         if (mPreview(start, duration)) {
            mStatus->SetLabel(
               XO("Preview ended. Adjust the range to listen again, or "
                  "import the recovered WAV.")
                  .Translation());
         }
         else {
            mStatus->SetLabel(XO("Preview preparation cancelled.").Translation());
         }
      }
      catch (const std::exception &error) {
         mStatus->SetLabel(
            XO("Preview failed: %s")
               .Format(Verbatim(wxString::FromUTF8(error.what())))
               .Translation());
      }
   }

   wxTextCtrl *mStart {};
   wxTextCtrl *mDuration {};
   wxStaticText *mStatus {};
   PreviewHandler mPreview;
};

class RawRecoverySettingsDialog final : public wxDialogWrapper
{
public:
   using PreviewHandler =
      std::function<bool(const WavRecovery::RawFormat &, double, double)>;

   RawRecoverySettingsDialog(
      wxWindow *parent, const std::filesystem::path &inputPath,
      WavRecovery::RawFormat initial,
      PreviewHandler preview)
      : wxDialogWrapper(
         parent, wxID_ANY, XO("Recover headerless audio"),
         wxDefaultPosition, wxDefaultSize,
         wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER),
        mInitial{initial},
        mPreview{std::move(preview)},
        mInputPath{inputPath}
   {
      SetName();

      auto *root = new wxBoxSizer{wxVERTICAL};
      auto *description = new wxStaticText{
         this, wxID_ANY,
         XO("The WAV format could not be read. Choose raw audio settings and "
            "preview a short section. These settings are assumptions; they "
            "cannot restore missing metadata.").Translation()};
      description->Wrap(500);
      root->Add(description, 0, wxALL | wxEXPAND, 16);

      auto *settings = new wxFlexGridSizer{2, 8, 8};
      settings->Add(
         new wxStaticText{this, wxID_ANY, XO("Encoding").Translation()},
         0, wxALIGN_CENTER_VERTICAL);
      mEncoding = new wxChoice{this, wxID_ANY};
      mEncoding->Append(XO("PCM").Translation());
      mEncoding->Append(XO("IEEE float").Translation());
      mEncoding->SetSelection(mInitial.encoding == 3 ? 1 : 0);
      settings->Add(mEncoding);

      settings->Add(
         new wxStaticText{this, wxID_ANY, XO("Bit depth").Translation()},
         0, wxALIGN_CENTER_VERTICAL);
      mBits = new wxChoice{this, wxID_ANY};
      for (const auto bits : {8, 16, 24, 32, 64})
         mBits->Append(wxString::Format(wxT("%d"), bits));
      const auto bitSelection = mBits->FindString(
         wxString::Format(wxT("%d"), mInitial.bitsPerSample));
      mBits->SetSelection(bitSelection == wxNOT_FOUND ? 1 : bitSelection);
      settings->Add(mBits);

      settings->Add(
         new wxStaticText{this, wxID_ANY, XO("Channels").Translation()},
         0, wxALIGN_CENTER_VERTICAL);
      mChannels = new wxChoice{this, wxID_ANY};
      for (int channels = 1; channels <= 32; ++channels)
         mChannels->Append(wxString::Format(wxT("%d"), channels));
      mChannels->SetSelection(
         std::clamp<int>(mInitial.channels, 1, 32) - 1);
      settings->Add(mChannels);

      settings->Add(
         new wxStaticText{this, wxID_ANY, XO("Sample rate (Hz)").Translation()},
         0, wxALIGN_CENTER_VERTICAL);
      mSampleRate = new wxTextCtrl{
         this, wxID_ANY, wxString::Format(wxT("%u"), mInitial.sampleRate)};
      settings->Add(mSampleRate);

      settings->Add(
         new wxStaticText{this, wxID_ANY, XO("Byte order").Translation()},
         0, wxALIGN_CENTER_VERTICAL);
      mByteOrder = new wxChoice{this, wxID_ANY};
      mByteOrder->Append(XO("Little-endian").Translation());
      mByteOrder->Append(XO("Big-endian").Translation());
      mByteOrder->SetSelection(mInitial.bigEndian ? 1 : 0);
      settings->Add(mByteOrder);

      settings->Add(
         new wxStaticText{this, wxID_ANY, XO("Skip bytes at start").Translation()},
         0, wxALIGN_CENTER_VERTICAL);
      mOffset = new wxTextCtrl{
         this, wxID_ANY, wxString::Format(wxT("%llu"),
            static_cast<unsigned long long>(mInitial.dataOffset))};
      settings->Add(mOffset);

      settings->Add(
         new wxStaticText{this, wxID_ANY, XO("Preview start (seconds)").Translation()},
         0, wxALIGN_CENTER_VERTICAL);
      mPreviewStart = new wxTextCtrl{this, wxID_ANY, wxT("0")};
      settings->Add(mPreviewStart);

      settings->Add(
         new wxStaticText{this, wxID_ANY, XO("Preview length (seconds)").Translation()},
         0, wxALIGN_CENTER_VERTICAL);
      mPreviewDuration = new wxTextCtrl{this, wxID_ANY, wxT("5")};
      settings->Add(mPreviewDuration);

      root->Add(settings, 0, wxLEFT | wxRIGHT | wxBOTTOM, 16);

      mStatus = new wxStaticText{this, wxID_ANY, wxEmptyString};
      mStatus->Wrap(500);
      root->Add(mStatus, 0, wxLEFT | wxRIGHT | wxBOTTOM | wxEXPAND, 16);

      auto *buttons = new wxBoxSizer{wxHORIZONTAL};
      auto *cancel = new wxButton{
         this, wxID_CANCEL, XO("Cancel").Translation()};
      auto *useSettings = new wxButton{
         this, wxID_OK, XO("Use settings").Translation()};
      auto *previewButton = new wxButton{
         this, PreviewButtonId, XO("Preview selection").Translation()};
      buttons->Add(cancel, 0, wxRIGHT, 8);
      buttons->AddStretchSpacer();
      buttons->Add(useSettings, 0, wxRIGHT, 8);
      buttons->Add(previewButton, 0);
      root->Add(buttons, 0, wxALL | wxEXPAND, 16);

      useSettings->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
         try {
            mFormat = ReadSettings();
            EndModal(wxID_OK);
         }
         catch (const std::exception &error) {
            SetStatus(error.what());
         }
      });
      previewButton->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
         Preview();
      });

      SetSizerAndFit(root);
      SetMinSize(wxSize{540, GetSize().GetHeight()});
      CentreOnParent();
   }

   const WavRecovery::RawFormat &GetFormat() const
   {
      return mFormat;
   }

private:
   WavRecovery::RawFormat ReadSettings() const
   {
      WavRecovery::RawFormat format;
      format.encoding = mEncoding->GetSelection() == 1 ? 3 : 1;
      long bits {};
      if (mBits->GetSelection() == wxNOT_FOUND
          || !mBits->GetStringSelection().ToLong(&bits)
          || bits < 0 || bits > std::numeric_limits<std::uint16_t>::max())
         throw WavRecovery::Error{"Choose a valid sample bit depth."};
      format.bitsPerSample = static_cast<std::uint16_t>(bits);
      format.channels = static_cast<std::uint16_t>(
         mChannels->GetSelection() + 1);
      long sampleRate {};
      if (!mSampleRate->GetValue().ToLong(&sampleRate)
          || sampleRate < 1
          || sampleRate > std::numeric_limits<std::uint32_t>::max())
         throw WavRecovery::Error{"Enter a valid sample rate."};
      format.sampleRate = static_cast<std::uint32_t>(sampleRate);
      long long offset {};
      if (!mOffset->GetValue().ToLongLong(&offset) || offset < 0)
         throw WavRecovery::Error{"Enter a non-negative byte offset."};
      format.dataOffset = static_cast<std::uint64_t>(offset);
      format.bigEndian = mByteOrder->GetSelection() == 1;
      WavRecovery::InspectRaw(mInputPath, format);
      return format;
   }

   void Preview()
   {
      try {
         const auto format = ReadSettings();
         double start {};
         double duration {};
         if (!mPreviewStart->GetValue().ToDouble(&start)
             || !mPreviewDuration->GetValue().ToDouble(&duration)
             || !std::isfinite(start) || !std::isfinite(duration)
             || start < 0.0 || duration <= 0.0) {
            throw WavRecovery::Error{
               "Enter a non-negative preview start and a positive length."};
         }
         if (mPreview(format, start, duration))
            SetStatus("Preview ended. Adjust settings and listen again if needed.");
         else
            SetStatus("Preview preparation cancelled.");
      }
      catch (const std::exception &error) {
         SetStatus(error.what());
      }
   }

   void SetStatus(const std::string &message)
   {
      mStatus->SetLabel(Verbatim(wxString::FromUTF8(message.c_str())).Translation());
      Layout();
      Fit();
   }

   WavRecovery::RawFormat mInitial;
   WavRecovery::RawFormat mFormat;
   PreviewHandler mPreview;
   std::filesystem::path mInputPath;
   wxChoice *mEncoding {};
   wxChoice *mBits {};
   wxChoice *mChannels {};
   wxChoice *mByteOrder {};
   wxTextCtrl *mSampleRate {};
   wxTextCtrl *mOffset {};
   wxTextCtrl *mPreviewStart {};
   wxTextCtrl *mPreviewDuration {};
   wxStaticText *mStatus {};
};

class WavRecoveryDialog final : public wxDialogWrapper
{
public:
   WavRecoveryDialog(AudacityProject &project, wxWindow *parent)
      : wxDialogWrapper(
         parent, wxID_ANY, XO("Recover damaged audio"),
         wxDefaultPosition, wxDefaultSize,
         wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER),
        mProject{project}
   {
      SetName();

      auto *root = new wxBoxSizer{wxVERTICAL};
      root->AddSpacer(8);

      auto *title = new wxStaticText{
         this, wxID_ANY, XO("Recover damaged audio").Translation()};
      auto titleFont = title->GetFont();
      titleFont.SetPointSize(titleFont.GetPointSize() + 3);
      titleFont.SetWeight(wxFONTWEIGHT_BOLD);
      title->SetFont(titleFont);
      root->Add(title, 0, wxLEFT | wxRIGHT | wxBOTTOM, 16);

      auto *description = new wxStaticText{
         this, wxID_ANY,
         XO("Choose the original and a destination for the recovered copy. "
            "The original recording is never modified.").Translation()};
      description->Wrap(480);
      root->Add(description, 0, wxLEFT | wxRIGHT | wxBOTTOM | wxEXPAND, 16);

      AddFileRow(
         *root, XO("Original WAV or raw audio file"), mInput,
         &WavRecoveryDialog::BrowseInput);
      AddFileRow(
         *root, XO("Recovered copy"), mOutput,
         &WavRecoveryDialog::BrowseOutput);

      mStatus = new wxStaticText{
         this, wxID_ANY,
         XO("Select a WAV or headerless raw audio file to begin.").Translation()};
      mStatus->Wrap(480);
      root->Add(mStatus, 0, wxLEFT | wxRIGHT | wxTOP | wxEXPAND, 16);

      auto *buttons = new wxBoxSizer{wxHORIZONTAL};
      buttons->AddStretchSpacer();
      auto *close = new wxButton{this, wxID_CANCEL, XO("Close").Translation()};
      auto *batch = new wxButton{
         this, wxID_ANY, XO("Batch recover...").Translation()};
      auto *recover = new wxButton{
         this, RecoverButtonId, XO("Recover audio").Translation()};
      buttons->Add(close, 0, wxRIGHT, 8);
      buttons->Add(batch, 0, wxRIGHT, 8);
      buttons->Add(recover, 0);
      recover->SetDefault();
      recover->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { Recover(); });
      batch->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { RecoverBatch(); });
      root->Add(buttons, 0, wxALL | wxEXPAND, 16);

      SetSizerAndFit(root);
      SetMinSize(wxSize{520, GetSize().GetHeight()});
      CentreOnParent();
   }

private:
   using BrowseHandler = void (WavRecoveryDialog::*)();

   void AddFileRow(wxBoxSizer &root, const TranslatableString &label,
                   wxTextCtrl *&field, BrowseHandler handler)
   {
      root.Add(
         new wxStaticText{this, wxID_ANY, label.Translation()},
         0, wxLEFT | wxRIGHT | wxTOP, 16);
      auto *row = new wxBoxSizer{wxHORIZONTAL};
      field = new wxTextCtrl{this, wxID_ANY};
      auto *browse = new wxButton{
         this, wxID_ANY, XO("Browse...").Translation()};
      row->Add(field, 1, wxRIGHT, 8);
      row->Add(browse, 0);
      browse->Bind(wxEVT_BUTTON, [this, handler](wxCommandEvent &) {
         (this->*handler)();
      });
      root.Add(row, 0, wxLEFT | wxRIGHT | wxTOP | wxEXPAND, 16);
   }

   void BrowseInput()
   {
      const wxFileName current{mInput->GetValue()};
      const auto selected = SelectFile(
         FileNames::Operation::Open,
         XO("Select audio to recover"),
         current.GetPath(),
         current.GetFullName(),
         wxT("wav"),
         { FileNames::FileType{ XO("WAV audio"), { wxT("wav") } },
           FileNames::AllFiles },
         wxFD_OPEN | wxFD_FILE_MUST_EXIST | wxRESIZE_BORDER,
         this);
      if (selected.empty())
         return;

      mInput->SetValue(selected);
      wxFileName output{selected};
      output.SetName(output.GetName() + wxT("_recovered"));
      output.SetExt(wxT("wav"));
      mOutput->SetValue(output.GetFullPath());
      mStatus->SetLabel(XO("Ready to inspect the audio file.").Translation());
   }

   void BrowseOutput()
   {
      const wxFileName current{mOutput->GetValue()};
      const auto selected = SelectFile(
         FileNames::Operation::Export,
         XO("Save recovered WAV copy"),
         current.GetPath(),
         current.GetFullName(),
         wxT("wav"),
         { FileNames::FileType{ XO("WAV audio"), { wxT("wav") } } },
         wxFD_SAVE | wxRESIZE_BORDER,
         this);
      if (!selected.empty())
         mOutput->SetValue(selected);
   }

   static std::filesystem::path ToPath(const wxString &path)
   {
      const auto utf8 = path.ToUTF8();
      if (!utf8)
         throw WavRecovery::Error{
            "The selected file path could not be converted."};
      return std::filesystem::u8path(utf8.data());
   }

   static TranslatableString InspectionSummary(
      const WavRecovery::Report &report, bool formatAssumed = false)
   {
      const auto format = report.encoding == 1
         ? XO("PCM").Translation()
         : XO("IEEE float").Translation();
      const auto formatLabel = formatAssumed
         ? XO("Assumed format").Translation()
         : XO("Detected format").Translation();

      wxString repairs;
      if (report.repairs.empty()) {
         repairs = XO("No repairs are needed; a separate copy will be created.")
            .Translation();
      }
      else {
         for (const auto &repair : report.repairs) {
            repairs += wxT("- ");
            repairs += wxString::FromUTF8(repair.c_str());
            repairs += wxT("\n");
         }
      }

      return XO(
         "%s: %s\n"
         "Channels: %d\n"
         "Sample rate: %d Hz\n"
         "Bit depth: %d\n"
         "Frames: %lld\n"
         "Duration: %.2f seconds\n\n"
         "Planned repairs:\n%s\n"
         "Continue with recovery?")
         .Format(
            Verbatim(formatLabel),
            Verbatim(format),
            static_cast<int>(report.channels),
            static_cast<int>(report.sampleRate),
            static_cast<int>(report.bitsPerSample),
            static_cast<long long>(report.frames),
            static_cast<double>(report.frames) / report.sampleRate,
            Verbatim(repairs));
   }

   static TranslatableString RawInspectionSummary(
      const WavRecovery::Report &report)
   {
      return XO(
         "The source format could not be read. The settings below are "
         "assumptions, not verified metadata. Listen to the preview before "
         "continuing.\n\n%s")
         .Format(Verbatim(InspectionSummary(report, true).Translation()));
   }

   void SaveRecoveredFragments()
   {
      try {
         const auto input = ToPath(mInput->GetValue());
         const auto fragments = WavRecovery::InspectFragments(input);
         if (fragments.fragments.size() < 2) {
            mStatus->SetLabel(
               mStatus->GetLabel()
               + XO("\nNo separate audio fragments were found.")
                  .Translation());
            return;
         }

         if (AudacityMessageBox(
                XO("Found %lld separate complete audio fragments. "
                   "Save each fragment as a separate WAV file?")
                   .Format(static_cast<long long>(fragments.fragments.size())),
                XO("Recover separate fragments"),
                wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION,
                this) != wxYES)
            return;

         wxDirDialog directoryDialog{
            this, XO("Choose fragment output directory").Translation(),
            wxFileName(mOutput->GetValue()).GetPath(),
            wxDD_DEFAULT_STYLE | wxDD_DIR_MUST_EXIST};
         if (directoryDialog.ShowModal() != wxID_OK)
            return;

         wxFileName recovered{mOutput->GetValue()};
         const auto baseName = recovered.GetName().ToUTF8();
         ProgressDialog progress{
            XO("Recovering audio fragments"),
            XO("Copying recoverable fragments...")};
         const auto outputs = WavRecovery::RecoverFragments(
            input,
            ToPath(directoryDialog.GetPath()),
            baseName.data(),
            [&progress](std::uint64_t copied, std::uint64_t total) {
               const auto percentage = total
                  ? static_cast<int>(
                     static_cast<double>(copied) / total * 100.0)
                  : 100;
               return progress.Update(
                  static_cast<double>(copied),
                  static_cast<double>(total),
                  XO("Copying fragments... %d%%").Format(percentage))
                  == ProgressResult::Success;
            });

         mStatus->SetLabel(
            mStatus->GetLabel()
            + XO("\nRecovered %lld separate fragments.")
               .Format(static_cast<long long>(outputs.size()))
               .Translation());
      }
      catch (const std::exception &error) {
         mStatus->SetLabel(
            mStatus->GetLabel()
            + XO("\nFragment recovery failed: %s")
               .Format(Verbatim(wxString::FromUTF8(error.what())))
               .Translation());
      }
   }

   void RecoverBatch()
   {
      wxFileDialog dialog{
         this,
         XO("Select audio files for batch recovery").Translation(),
         wxEmptyString,
         wxEmptyString,
         wxT("WAV audio (*.wav)|*.wav|All files (*.*)|*.*"),
         wxFD_OPEN | wxFD_FILE_MUST_EXIST | wxFD_MULTIPLE
            | wxRESIZE_BORDER};
      if (dialog.ShowModal() != wxID_OK)
         return;

      wxArrayString selected;
      dialog.GetPaths(selected);
      if (selected.IsEmpty())
         return;

      const bool useRawSettings = AudacityMessageBox(
         XO("Are all selected files headerless raw audio? If yes, the same "
            "assumed format and byte order will be applied to every file. "
            "Choose No to recover WAV files."),
         XO("Choose batch recovery mode"),
         wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION,
         this) == wxYES;

      std::vector<std::filesystem::path> inputs;
      inputs.reserve(selected.size());
      for (const auto &file : selected)
         inputs.push_back(ToPath(file));

      auto rawFormat = std::optional<WavRecovery::RawFormat>{};
      if (useRawSettings) {
         WavRecovery::RawFormat initial;
         RawRecoverySettingsDialog settings{
            this, inputs.front(), initial,
            [this, input = inputs.front(), fileName = selected[0]](
               const WavRecovery::RawFormat &format,
               double start, double duration) {
               const auto rawReport = WavRecovery::InspectRaw(input, format);
               return PlayAudioPreview(
                  mProject, fileName, rawReport, &format, start, duration);
            }};
         if (settings.ShowModal() != wxID_OK)
            return;
         rawFormat = settings.GetFormat();
      }

      wxDirDialog directoryDialog{
         this, XO("Choose batch output directory").Translation(),
         wxEmptyString,
         wxDD_DEFAULT_STYLE | wxDD_DIR_MUST_EXIST};
      if (directoryDialog.ShowModal() != wxID_OK)
         return;

      try {
         ProgressDialog progress{
            rawFormat
               ? XO("Batch recovering raw audio")
               : XO("Batch recovering WAV files"),
            XO("Recovering the selected files...")};
         const auto updateProgress =
            [&progress](std::uint64_t copied, std::uint64_t total) {
               return progress.Update(
                  static_cast<double>(copied),
                  static_cast<double>(total),
                  XO("Recovering batch..."))
                  == ProgressResult::Success;
            };
         const auto outputDirectory = ToPath(directoryDialog.GetPath());
         const auto results = rawFormat
            ? WavRecovery::RecoverRawBatch(
               inputs, outputDirectory, *rawFormat, updateProgress)
            : WavRecovery::RecoverBatch(
               inputs, outputDirectory, updateProgress);
         const auto reportPath = WavRecovery::WriteBatchReport(
            outputDirectory, results);

         std::size_t succeeded {};
         std::size_t failed {};
         bool cancelled {};
         wxString summary;
         for (const auto &result : results) {
            if (result.cancelled)
               cancelled = true;
            else if (result.success)
               ++succeeded;
            else
               ++failed;
         }
         summary = cancelled
            ? XO("Batch recovery cancelled: %lld succeeded.")
               .Format(static_cast<long long>(succeeded))
               .Translation()
            : XO("Batch recovery finished: %lld succeeded, %lld failed.")
               .Format(
                  static_cast<long long>(succeeded),
                  static_cast<long long>(failed))
               .Translation();
         summary += XO("\nReport: %s")
            .Format(Verbatim(wxString::FromUTF8(
               reportPath.filename().string().c_str())))
            .Translation();
         mStatus->SetLabel(summary);

         wxString details = summary + wxT("\n\n");
         for (const auto &result : results) {
            wxFileName file{wxString::FromUTF8(
               result.input.filename().string().c_str())};
            if (result.success) {
               details += XO("OK: %s")
                  .Format(Verbatim(file.GetFullName()))
                  .Translation();
            }
            else {
               details += XO("FAILED: %s - %s")
                  .Format(
                     Verbatim(file.GetFullName()),
                     Verbatim(wxString::FromUTF8(result.error.c_str())))
                  .Translation();
            }
            details += wxT("\n");
         }
         AudacityMessageBox(
            Verbatim(details),
            XO("Batch recovery report"),
            wxOK | wxICON_INFORMATION,
            this);
      }
      catch (const WavRecovery::Cancelled &) {
         mStatus->SetLabel(
            XO("Batch recovery cancelled. Completed copies were kept.")
               .Translation());
      }
      catch (const std::exception &error) {
         mStatus->SetLabel(
            XO("Batch recovery failed: %s")
               .Format(Verbatim(wxString::FromUTF8(error.what())))
               .Translation());
      }
      Layout();
      Fit();
   }

   void SaveRecoveryPackage(
      const WavRecovery::Report &report,
      const std::optional<WavRecovery::RawFormat> &rawFormat)
   {
      if (AudacityMessageBox(
             XO("Create an .mc7 recovery package with the report, original "
                "file, and recovered WAV?"),
             XO("Save recovery package"),
             wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION,
             this) != wxYES)
         return;

      wxFileName package{mOutput->GetValue()};
      package.SetName(package.GetName() + wxT("_report"));
      package.SetExt(wxT("mc7"));
      const auto selected = SelectFile(
         FileNames::Operation::Export,
         XO("Save MC7 recovery package"),
         package.GetPath(),
         package.GetFullName(),
         wxT("mc7"),
         { FileNames::FileType{ XO("MC7 recovery package"), { wxT("mc7") } } },
         wxFD_SAVE | wxRESIZE_BORDER,
         this);
      if (selected.empty())
         return;

      try {
         const auto reportText = WavRecovery::FormatRecoveryReport(
            ToPath(mInput->GetValue()),
            ToPath(mOutput->GetValue()),
            report,
            rawFormat ? &*rawFormat : nullptr);
         ProgressDialog progress{
            XO("Creating recovery package"),
            XO("Packing recovery report and files...")};
         WavRecovery::CreateRecoveryPackage(
            ToPath(selected),
            ToPath(mInput->GetValue()),
            ToPath(mOutput->GetValue()),
            reportText,
            [&progress](std::uint64_t copied, std::uint64_t total) {
               return progress.Update(
                  static_cast<double>(copied),
                  static_cast<double>(total),
                  XO("Packing recovery files...")
               ) == ProgressResult::Success;
            });
         mStatus->SetLabel(
            mStatus->GetLabel()
            + XO("\nSaved recovery package: %s")
               .Format(Verbatim(selected))
               .Translation());
      }
      catch (const std::exception &error) {
         mStatus->SetLabel(
            mStatus->GetLabel()
            + XO("\nCould not create recovery package: %s")
               .Format(Verbatim(wxString::FromUTF8(error.what())))
               .Translation());
      }
   }

   void Recover()
   {
      if (mInput->GetValue().empty() || mOutput->GetValue().empty()) {
         mStatus->SetLabel(
            XO("Choose both the original and destination files.").Translation());
         return;
      }

      try {
         const auto input = ToPath(mInput->GetValue());
         const auto output = ToPath(mOutput->GetValue());
         auto rawFormat = std::optional<WavRecovery::RawFormat>{};
         auto inspection = WavRecovery::Report{};
         try {
            inspection = WavRecovery::Inspect(input);
         }
         catch (const WavRecovery::Error &error) {
            if (AudacityMessageBox(
                   XO("The WAV header could not be read:\n%s\n\n"
                      "Try interpreting the file as raw audio data? "
                      "The format must be selected manually.")
                      .Format(Verbatim(wxString::FromUTF8(error.what()))),
                   XO("Try raw audio recovery"),
                   wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION,
                   this) != wxYES) {
               mStatus->SetLabel(
                  XO("Recovery cancelled before writing. No output file was created.")
                     .Translation());
               return;
            }

            WavRecovery::RawFormat initial;
            RawRecoverySettingsDialog settings{
               this, input, initial,
               [this, input, fileName = mInput->GetValue()](
                  const WavRecovery::RawFormat &format,
                  double start, double duration) {
                  const auto rawReport =
                     WavRecovery::InspectRaw(input, format);
                  return PlayAudioPreview(
                     mProject, fileName, rawReport, &format, start, duration);
               }};
            if (settings.ShowModal() != wxID_OK) {
               mStatus->SetLabel(
                  XO("Raw audio recovery cancelled. No output file was created.")
                     .Translation());
               return;
            }
            rawFormat = settings.GetFormat();
            inspection = WavRecovery::InspectRaw(input, *rawFormat);
         }

         const auto summary = rawFormat
            ? RawInspectionSummary(inspection)
            : InspectionSummary(inspection);
         if (AudacityMessageBox(
                summary,
                XO("Review recovery plan"),
                wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION,
                this) != wxYES) {
            mStatus->SetLabel(
               XO("Recovery cancelled before writing. No output file was created.")
                  .Translation());
            Layout();
            Fit();
            return;
         }

         ProgressDialog progress{
            rawFormat ? XO("Recover raw audio") : XO("Recover damaged WAV"),
            XO("Copying audio data...")};
         const auto progressCallback =
            [&progress](std::uint64_t copied, std::uint64_t total) {
            const auto percentage = total
               ? static_cast<int>(
                  static_cast<double>(copied) / total * 100.0)
               : 100;
            return progress.Update(
               static_cast<double>(copied),
               static_cast<double>(total),
               XO("Copying audio data... %d%%").Format(percentage))
               == ProgressResult::Success;
         };
         const auto report = rawFormat
            ? WavRecovery::RecoverRaw(
               input, output, *rawFormat, progressCallback)
            : WavRecovery::Recover(input, output, progressCallback);
         if (rawFormat) {
            mStatus->SetLabel(
               XO("Recovered using the assumed raw audio settings and "
                  "verified %lld frames at %d Hz.\n"
                  "Check the audio before relying on it.\nSaved to: %s")
                  .Format(static_cast<long long>(report.frames),
                          static_cast<int>(report.sampleRate),
                          Verbatim(mOutput->GetValue()))
                  .Translation());
         }
         else if (report.repairs.empty()) {
            mStatus->SetLabel(
               XO("The WAV structure was valid. Created a separate copy "
                  "verified with %lld frames at %d Hz.\nSaved to: %s")
                  .Format(static_cast<long long>(report.frames),
                          static_cast<int>(report.sampleRate),
                          Verbatim(mOutput->GetValue()))
                  .Translation());
         }
         else {
            mStatus->SetLabel(
               XO("Recovery completed and verified with %d repair(s): "
                  "%lld frames at %d Hz.\n"
                  "The original was not changed.\nSaved to: %s")
                  .Format(static_cast<int>(report.repairs.size()),
                          static_cast<long long>(report.frames),
                          static_cast<int>(report.sampleRate),
                          Verbatim(mOutput->GetValue()))
                  .Translation());
         }

         const auto previewDuration =
            static_cast<double>(report.frames) / report.sampleRate;
         WavRecoveryPreviewDialog preview{
            this, previewDuration,
            [this, fileName = mOutput->GetValue(), report](
               double start, double duration) {
               return PlayAudioPreview(
                  mProject, fileName, report, nullptr, start, duration);
            }};
         if (preview.ShowModal() == wxID_OK) {
            if (ProjectFileManager::Get(mProject).Import(mOutput->GetValue())) {
               mStatus->SetLabel(
                  mStatus->GetLabel()
                  + XO("\nThe recovered WAV was imported into the current project.")
                       .Translation());
            }
            else {
               mStatus->SetLabel(
                  mStatus->GetLabel()
                  + XO("\nThe recovered WAV was saved, but could not be imported.")
                       .Translation());
            }
         }
         SaveRecoveredFragments();
         SaveRecoveryPackage(report, rawFormat);
      }
      catch (const WavRecovery::Cancelled &) {
         mStatus->SetLabel(
            XO("Recovery cancelled. The incomplete copy was removed.")
               .Translation());
      }
      catch (const std::exception &error) {
         mStatus->SetLabel(
            XO("Recovery failed: %s")
               .Format(Verbatim(wxString::FromUTF8(error.what())))
               .Translation());
      }
      Layout();
      Fit();
   }

   AudacityProject &mProject;
   wxTextCtrl *mInput {};
   wxTextCtrl *mOutput {};
   wxStaticText *mStatus {};
};

}

void ShowWavRecoveryDialog(AudacityProject &project, wxWindow *parent)
{
   WavRecoveryDialog{project, parent}.ShowModal();
}
