#include "UI/SwitchImagePicker.h"

#include <vector>

#include "Common/File/DirListing.h"
#include "Common/UI/View.h"
#include "Common/UI/ViewGroup.h"
#include "UI/SimpleDialogScreen.h"

namespace {

class ImagePicker : public UISimpleBaseDialogScreen {
public:
	ImagePicker(const Path &start, std::function<void(const Path &)> selected)
		: UISimpleBaseDialogScreen(Path(), SimpleDialogFlags::ContentsCanScroll), path_(start), selected_(std::move(selected)) {}
	std::string_view GetTitle() const override { return "Choose image"; }
	const char *tag() const override { return "SwitchImagePicker"; }
	void CreateDialogViews(UI::ViewGroup *parent) override {
		using namespace UI;
		if (path_.CanNavigateUp()) {
			parent->Add(new Choice(".."))->OnClick.Add([this](EventParams &) {
				path_ = path_.NavigateUp();
				RecreateViews();
			});
		}
		std::vector<File::FileInfo> files;
		File::GetFilesInDir(path_, &files, "png:jpg:jpeg:");
		for (const auto &file : files) {
			parent->Add(new Choice(file.name))->OnClick.Add([this, file](EventParams &) {
				if (file.isDirectory) {
					path_ = file.fullName;
					RecreateViews();
				} else {
					selected_(file.fullName);
					TriggerFinish(DR_OK);
				}
			});
		}
	}

private:
	Path path_;
	std::function<void(const Path &)> selected_;
};
}  // namespace

UIScreen *CreateSwitchImagePickerScreen(const Path &start, std::function<void(const Path &)> selected) {
	return new ImagePicker(start, std::move(selected));
}
