PRISM - audio visualizer for Logic Pro (Audio Unit)

INSTALL (once)
1. No Xcode needed. If Apple's Command Line Tools are missing, the script offers to install them.
2. Unzip this folder.
3. Open Terminal, type:  bash   (with a space), drag build.sh into the window, press Return.
   The first build downloads the JUCE framework and takes a few minutes.

USE
Quit and reopen Logic. On the Stereo Out channel (to see the whole mix) or any track:
Audio FX > Audio Units > HomeMade > Prism
Press play. Pick Waves, Shapes or Particles. Drag the corner to resize.
The audio passes through unchanged.

REMOVE
Delete ~/Library/Audio/Plug-Ins/Components/Prism.component

CHANGE THE LOOK
Edit Source/Plugin.cpp (drawWaves, drawShapes, drawParticles), then run build.sh again.
