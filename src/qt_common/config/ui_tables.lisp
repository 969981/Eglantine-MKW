;; SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
;; SPDX-License-Identifier: GPL-3.0-or-later

(defpalette "neutral_light"
  :window #xeff0f1 :base #xffffff :alternate-base #xf5f6f7 :button #xfcfcfc
  :text #x232629 :disabled-text #x656e76 :light #xffffff :midlight #xf6f7f8
  :mid #xc0c6cb :dark #x92999f :shadow #x6a737b :highlight #x006e9c
  :highlighted-text #xffffff :link #x006e9c :link-visited #x694798)

(defpalette "neutral_dark"
  :window #x2a2e32 :base #x1b1e20 :alternate-base #x232629 :button #x383e44
  :text #xeff0f1 :disabled-text #x90979e :light #x474e55 :midlight #x3b4147
  :mid #x525960 :dark #x171a1c :shadow #x101214 :highlight #x45b3eb
  :highlighted-text #x171a1c :link #x45b3eb :link-visited #xc5a4ee)

(defpalette "eglantine_light"
  :window #xfbf3f6 :base #xffffff :alternate-base #xf6e8ed :button #xfbeff3
  :text #x2e1820 :disabled-text #x7f626c :light #xffffff :midlight #xf0dbe2
  :mid #xddbcc8 :dark #xb58d9a :shadow #x8a6472 :highlight #xc2185b
  :highlighted-text #xffffff :link #xc2185b :link-visited #x9e1b48)

(defpalette "eglantine_dark"
  :window #x211519 :base #x170f12 :alternate-base #x2a1b20 :button #x332127
  :text #xf8eef1 :disabled-text #xa48c94 :light #x5e3d48 :midlight #x3e2931
  :mid #x4d333c :dark #x120a0d :shadow #x0a0608 :highlight #xff8fab
  :highlighted-text #x1f0f14 :link #xff8fab :link-visited #xd9a8c4)

(defpalette "high_contrast_light"
  :window #xffffff :base #xffffff :alternate-base #xebebeb :button #xe6e6e6
  :text #x000000 :disabled-text #x373737 :light #xd0d0d0 :midlight #xd0d0d0
  :mid #x909090 :dark #x909090 :shadow #x606060 :highlight #x003da6
  :highlighted-text #xffffff :link #x003da6 :link-visited #x003da6)

(defpalette "high_contrast_dark"
  :window #x000000 :base #x000000 :alternate-base #x141414 :button #x1e1e1e
  :text #xffffff :disabled-text #xc8c8c8 :light #x3a3a3a :midlight #x3a3a3a
  :mid #x707070 :dark #x707070 :shadow #x000000 :highlight #xffe000
  :highlighted-text #x000000 :link #xffe000 :link-visited #xffe000)

(defpalette "briar_dark"
  :window #x181719 :base #x131215 :alternate-base #x211f23 :button #x211f23
  :text #xf2edef :disabled-text #x91848d :light #x40363d :midlight #x312a30
  :mid #x776b73 :dark #x131215 :shadow #x0f0e10 :highlight #xefa4b5
  :highlighted-text #x24151d :link #xefa4b5 :link-visited #xd9a8c4)

(deftheme "system" :name "System" :palette "neutral_light")
(deftheme "default_light" :name "Default Light" :palette "neutral_light"
  :gpu-accurate-text-color #x000000)
(deftheme "default_dark" :name "Default Dark" :palette "neutral_dark" :dark t
  :gpu-accurate-text-color #xffffff)
(deftheme "eglantine_light" :name "Eglantine Light" :palette "eglantine_light"
  :gpu-fast-color #xffb2b8 :gpu-accurate-color #xe6bdbe)
(deftheme "eglantine_dark" :name "Eglantine Dark" :palette "eglantine_dark" :dark t
  :gpu-fast-color #x561d25 :gpu-accurate-color #x44292b)
(deftheme "high_contrast_light" :name "High Contrast Light" :palette "high_contrast_light"
  :high-contrast t)
(deftheme "high_contrast_dark" :name "High Contrast Dark" :palette "high_contrast_dark" :dark t
  :high-contrast t)
(deftheme "briar_dark" :name "Briar Dark" :palette "briar_dark" :dark t
  :focus-color #xffe1c8 :muted-color #xbcb2b8 :success-color #xa6d4ae
  :accent-hover-color #xfac0cd :accent-pressed-color #xdb8fa4
  :library-selected-color #x392831)

(defhotkey "Audio Mute/Unmute" :keys "Ctrl+M" :controller "Home+Dpad_Right" :context "WindowShortcut")
(defhotkey "Audio Volume Down" :keys "-" :controller "Home+Dpad_Down" :context "ApplicationShortcut" :repeat t)
(defhotkey "Audio Volume Up" :keys "=" :controller "Home+Dpad_Up" :context "ApplicationShortcut" :repeat t)
(defhotkey "Browse Public Game Lobby" :keys "Ctrl+B" :context "ApplicationShortcut")
(defhotkey "Capture Screenshot" :keys "Ctrl+P" :controller "Screenshot" :context "WidgetWithChildrenShortcut")
(defhotkey "Change Adapting Filter" :keys "F8" :controller "Home+L" :context "ApplicationShortcut")
(defhotkey "Change Docked Mode" :keys "F10" :controller "Home+X" :context "ApplicationShortcut")
(defhotkey "Change GPU Mode" :keys "F9" :controller "Home+R" :context "ApplicationShortcut")
(defhotkey "Configure" :keys "Ctrl+," :context "WidgetWithChildrenShortcut")
(defhotkey "Configure Current Game" :keys "Ctrl+." :context "WidgetWithChildrenShortcut")
(defhotkey "Continue/Pause Emulation" :keys "F4" :controller "Home+Plus" :context "WindowShortcut")
(defhotkey "Create Room" :keys "Ctrl+N" :context "ApplicationShortcut")
(defhotkey "Direct Connect to Room" :keys "Ctrl+C" :context "ApplicationShortcut")
(defhotkey "Exit Eglantine" :keys "Ctrl+Q" :controller "Home+Minus" :context "WindowShortcut")
(defhotkey "Exit Fullscreen" :keys "Esc" :context "WindowShortcut")
(defhotkey "Fullscreen" :keys "F11" :controller "Home+B" :context "WindowShortcut")
(defhotkey "Leave Room" :keys "Ctrl+L" :context "ApplicationShortcut")
(defhotkey "Load File" :keys "Ctrl+O" :context "WidgetWithChildrenShortcut")
(defhotkey "Load State" :keys "Shift+F7" :context "WindowShortcut")
(defhotkey "Next Save Slot" :keys "Shift+F2" :context "WindowShortcut")
(defhotkey "Previous Save Slot" :keys "Shift+F1" :context "WindowShortcut")
(defhotkey "Restart Emulation" :keys "F6" :controller "R+Plus+Minus" :context "WindowShortcut")
(defhotkey "Report a Bug" :keys "Ctrl+F12" :context "ApplicationShortcut")
(defhotkey "Save State" :keys "Shift+F5" :context "WindowShortcut")
(defhotkey "Show Current Room" :keys "Ctrl+R" :context "ApplicationShortcut")
(defhotkey "Stop Emulation" :keys "F5" :controller "L+Plus+Minus" :context "WindowShortcut")
(defhotkey "TAS Record" :keys "Ctrl+F7" :context "ApplicationShortcut")
(defhotkey "TAS Reset" :keys "Ctrl+F6" :context "ApplicationShortcut")
(defhotkey "TAS Start/Stop" :keys "Ctrl+F5" :context "ApplicationShortcut")
(defhotkey "Toggle Filter Bar" :keys "Ctrl+F" :context "WindowShortcut")
(defhotkey "Toggle Framerate Limit" :keys "Ctrl+U" :controller "Home+Y" :context "ApplicationShortcut")
(defhotkey "Toggle Mouse Panning" :keys "Ctrl+F9" :context "ApplicationShortcut")
(defhotkey "Toggle Performance Overlay" :keys "Ctrl+V" :context "WindowShortcut")
(defhotkey "Toggle Renderdoc Capture" :context "ApplicationShortcut")
(defhotkey "Toggle Slow Speed" :keys "Ctrl+X" :context "ApplicationShortcut")
(defhotkey "Toggle Status Bar" :keys "Ctrl+S" :context "WindowShortcut")
(defhotkey "Toggle Switch 2 Joy-Con Join/Split" :keys "Ctrl+J" :context "ApplicationShortcut")
(defhotkey "Toggle Switch 2 PC Mouse Mode" :keys "F9" :context "ApplicationShortcut")
(defhotkey "Toggle Turbo Speed" :keys "Ctrl+Z" :context "ApplicationShortcut")
