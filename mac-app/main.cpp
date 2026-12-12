// Windowed macOS host for the same translated code, for testing without a phone.

#include <rex/app/title_app.h>

#include "generated/default/ncaa14_init.h"
#include "renderer_options.h"

void StartInputScript();  // input_script.cpp

class Ncaa14App : public rex::app::TitleApp {
 public:
  Ncaa14App() : TitleApp("ncaa14", kPPCImageConfig) {
    ncaa14::PreferSynchronousShaderCompilation();
  }

 protected:
  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title) override {
    StartInputScript();
    return TitleApp::OnTitleLaunch(title);
  }
};

REX_TITLE_APP(Ncaa14App)
