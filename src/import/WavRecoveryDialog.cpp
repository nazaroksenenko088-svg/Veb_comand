// SPDX-License-Identifier: GPL-2.0-or-later

#include "WavRecoveryDialog.h"

#include "FileNames.h"
#include "SelectFile.h"
#include "WavRecovery.h"
#include "wxPanelWrapper.h"

#include <wx/button.h>
#include <wx/filedlg.h>
#include <wx/filename.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

#include <exception>
#include <filesystem>

namespace {

constexpr wxWindowID RecoverButtonId = wxID_HIGHEST + 17;

class WavRecoveryDialog final : public wxDialogWrapper
{
public:
   explicit WavRecoveryDialog(wxWindow *parent)
      : wxDialogWrapper(
         parent, wxID_ANY, XO("Recover damaged WAV"),
         wxDefaultPosition, wxDefaultSize,
         wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
   {
      SetName();

      auto *root = new wxBoxSizer{wxVERTICAL};
      root->AddSpacer(8);

      auto *title = new wxStaticText{
         this, wxID_ANY, XO("Recover a damaged WAV file").Translation()};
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
         *root, XO("Original WAV file"), mInput,
         &WavRecoveryDialog::BrowseInput);
      AddFileRow(
         *root, XO("Recovered copy"), mOutput,
         &WavRecoveryDialog::BrowseOutput);

      mStatus = new wxStaticText{
         this, wxID_ANY, XO("Select a WAV file to begin.").Translation()};
      mStatus->Wrap(480);
      root->Add(mStatus, 0, wxLEFT | wxRIGHT | wxTOP | wxEXPAND, 16);

      auto *buttons = new wxBoxSizer{wxHORIZONTAL};
      buttons->AddStretchSpacer();
      auto *close = new wxButton{this, wxID_CANCEL, XO("Close").Translation()};
      auto *recover = new wxButton{
         this, RecoverButtonId, XO("Recover audio").Translation()};
      buttons->Add(close, 0, wxRIGHT, 8);
      buttons->Add(recover, 0);
      recover->SetDefault();
      recover->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { Recover(); });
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
         XO("Select a WAV file to recover"),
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
      mStatus->SetLabel(XO("Ready to inspect the WAV file.").Translation());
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

   void Recover()
   {
      if (mInput->GetValue().empty() || mOutput->GetValue().empty()) {
         mStatus->SetLabel(
            XO("Choose both the original and destination files.").Translation());
         return;
      }

      try {
         const auto report = WavRecovery::Recover(
            ToPath(mInput->GetValue()), ToPath(mOutput->GetValue()));
         if (report.repairs.empty()) {
            mStatus->SetLabel(
               XO("The WAV structure was valid. Created a separate copy "
                  "with %lld frames at %d Hz.\nSaved to: %s")
                  .Format(static_cast<long long>(report.frames),
                          static_cast<int>(report.sampleRate),
                          Verbatim(mOutput->GetValue()))
                  .Translation());
         }
         else {
            mStatus->SetLabel(
               XO("Recovery completed with %d repair(s): %lld frames at %d Hz.\n"
                  "The original was not changed.\nSaved to: %s")
                  .Format(static_cast<int>(report.repairs.size()),
                          static_cast<long long>(report.frames),
                          static_cast<int>(report.sampleRate),
                          Verbatim(mOutput->GetValue()))
                  .Translation());
         }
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

   wxTextCtrl *mInput {};
   wxTextCtrl *mOutput {};
   wxStaticText *mStatus {};
};

}

void ShowWavRecoveryDialog(wxWindow *parent)
{
   WavRecoveryDialog{parent}.ShowModal();
}
