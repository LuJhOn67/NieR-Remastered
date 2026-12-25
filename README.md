# NieR Remastered

A graphics mod for **NieR:Automata** (Steam: the October 2026 update and the July 2021 version) that runs the game on **Vulkan** through a custom DXVK fork and adds **NVIDIA DLSS (DLAA)**, an **in-game settings menu** and **frame generation**, plus tools to **AI-remaster** the world textures.

[العربية ↓](#العربية)

## Features

- **Vulkan renderer**: a fork of [DXVK](https://github.com/doitsujin/dxvk) 3.1.1 with the NieR additions.
- **DLSS (DLAA)**: anti-aliasing at native resolution, with camera motion vectors and jitter injected into the game. Presets J, K, L, M.
- **In-game menu (Page Up)**: turn DLSS on/off, change the preset and frame generation. It only shows options your GPU supports. Choices are saved to `nier_mod.ini`.
- **Frame generation, 2x (RTX 50 series)**: through NVIDIA Smooth Motion. The game keeps running at 60 fps internally, so events, cutscenes and hacking keep working, while you see 120 fps.
- **Texture remaster tools**: extract, AI-upscale (Real-ESRGAN) and repack the albedo textures of buildings, trees and the world.
- **Works with ReShade** installed in Vulkan mode.
- Experimental ray traced ambient occlusion, **off** by default.

## Requirements

- Windows 10/11, NieR:Automata on Steam: the October 2026 update or the July 2021 update.
- A GPU with Vulkan 1.3.
- DLSS: an NVIDIA RTX GPU. Frame generation: an RTX 50 series GPU.

## Install

1. Download the latest zip from [Releases](../../releases) and extract it anywhere.
2. Run `install.bat`. It looks for the game in the default Steam folder and asks for the folder if it is somewhere else. You can also copy `d3d11.dll`, `dxgi.dll`, `nvngx_dlss.dll` and `dxvk.conf` next to `NieRAutomata.exe` yourself.
3. Start the game and set **Anti-Aliasing to Off** in the game's graphics settings. DLSS replaces it.
4. Press **Page Up** for the mod menu. Use **Up/Down** to select a row and **Left/Right** to change it.

The first minutes can stutter a little while Vulkan shaders are compiled. That only happens once.

**Uninstall:** run `uninstall.bat`. It removes the mod and restores any files it replaced. If you copied the files yourself, delete them yourself.

## Menu

| Row | Values |
|---|---|
| DLSS (DLAA) | On / Off |
| Preset | Default, J, K, L, M |
| Frame Gen | Off / 2x Smooth Motion. Restart the game after changing it. |
| Status | waiting for gameplay, running, set the game's Anti-Aliasing to Off, error |

## Optional

- **ReShade**: install [ReShade](https://reshade.me) for `NieRAutomata.exe` and pick **Vulkan**. Its effects apply on top of the DLSS image. If you use an ambient occlusion effect (MXAO), do not stack it with another AO.
- **Not compatible** with other mods that replace `d3d11.dll` or `dxgi.dll` (FAR, Special K, stock DXVK).

## Texture remaster (advanced)

The remastered textures are **not included**. They are Square Enix's assets, and the full set is about 21 GB. You build them yourself from your own copy of the game:

1. Install Python 3.12 with `pip install numpy pillow`.
2. Put [Real-ESRGAN ncnn-vulkan](https://github.com/xinntao/Real-ESRGAN/releases) in `tools\realesrgan\x\`, and [texconv](https://github.com/microsoft/DirectXTex/releases) in `tools\texconv\`.
3. Extract the world and building models:
   ```
   python remaster\cpk.py extract "<game>\data\data*.cpk" --match "bg/*" --out work\raw
   python remaster\cpk.py extract "<game>\data\data*.cpk" --match "wd*" --out work\raw
   python remaster\catalog.py catalog.json
   ```
4. Upscale and repack. This takes hours on the first run; results are cached in `work\upscaled`:
   ```
   python remaster\remaster.py --out out\data
   ```
5. Copy the contents of `out\data` into `<game>\data`. The game prefers loose files over its archives.

**Memory limit:** the game reserves a fixed amount of memory per world area. Without a budget the remaster stops the game in the city with `Ran out of memory while loading ...dtt`, even with [Wolf's Limit Break](https://www.nexusmods.com/nierautomata/mods/70). Build it with a budget that keeps every file at most 25% bigger:
`python remaster\remaster.py --budget 1.25 --out out\data`

## 4K texture packs (Special K style)

Packs whose files are named after the CRC32C of the original texture (`XXXXXXXX.dds`, for example "4K AI Textures RePacked" on Nexus) work without touching the game files: the mod swaps each texture when the game creates it, so the textures never use the game's fixed memory and never cause `Ran out of memory`.

1. `pip install crc32c`, then match the pack against your game (reads the CPKs directly, a few minutes):
   ```
   python remaster\map_4k_cpk.py "<pack>\textures" "<game>\data\data*.cpk" out\pack_map.json
   ```
2. Put the matched files into `<game>\nier_textures\` under their new names (hard links on the same drive, so no extra space):
   ```
   python remaster\link_4k_pack.py "<pack>\textures" out\pack_map.json "<game>"
   ```
3. Optional, in `dxvk.conf`: `d3d11.nierTexturesMaxSize` is the largest size uploaded per texture. The default is `2048` (a quarter of the VRAM of 4K, and only the mips that are uploaded are read from disk, so loading does not stutter). `0` = no limit.

BC7 replacements of BC1/BC3 originals are supported; the game's sRGB choice is kept.

## Known issues

- DLSS only knows the camera motion, not the motion of characters, so fast-moving characters can leave a slight trail.
- DLSS needs the game's Anti-Aliasing (MSAA) off. The menu tells you if it is on.
- In the experimental DX12 picture (the engine's test mode), turning the game's Anti-Aliasing (MSAA) on turns the screen black. The DX12 renderer does not support MSAA yet, so keep it off there. Not fixed yet.
- LodMod (`xinput1_4.dll`) does not load on the October 2026 update, so its settings do nothing there.
- With the 4K AI texture pack from Nexus, some buildings turn black. Found by testing with and without the pack (the engine, ReShade and our own upscaled textures are not the cause). The file that does it is not found yet.
- With our own upscaled textures, the desert ground can show one flat colour with a white band moving over it. Not fixed yet.
  - **Possible solution (untested):** take the desert ground textures of our set out of `nier_textures` (move them to another folder) and play in the desert again. If the white band goes, those files are the cause. If it stays, the cause is not a texture (maybe a shader or a shadow).
- Small trees can turn white now and then, and some models show "vertex explosions" (stretched shapes). Seen without ReShade, with the engine on. The cause is not known yet: it may be our upscaled textures (the leaves' transparency), the modified DXVK, or the engine. Not fixed yet.
- Some textures flicker, at times to black. It was seen just after loading a save, without ReShade, and went away by itself; it has been reported again since. The cause is not known yet. Not fixed yet.

## NieR Recomp engine (in development)

`engine/` is the start of a new renderer for the game. It is a `dinput8.dll` that loads into `NieRAutomata.exe`, finds the game's own rendering layer (`Hw::cGraphicDeviceDx11`, `Hw::cGraphicContextDx11`, `Hw::cComputeContextDx11`) at run time through RTTI, and moves its work onto **DirectX 12** step by step (Vulkan later). The goal is drawing on DX12, then ray tracing, new shaders, an unlocked frame rate and native DLSS Frame Generation.

It is a preview for developers and **does not change the picture yet**: the game still draws through the DXVK fork, while the engine copies the game's resources to DX12 next to it and checks them. It writes a log to `nier_engine\engine.log` in the game folder. It needs about 2 GB of extra VRAM (the DX12 copies) and a little CPU time each frame, with nothing to see yet: for developers only.

**Progress**

**Remaster** (our DX12 renderer under the original game)

![Remaster 55% overall. Stage 0 proxy DLL 100%, stage 1 hooks 100%, stage 2 copy to DX12 100%, stage 3 drawing on DX12 90%, stage 4 ray tracing 0%. Full game recompile approximately 5%.](.github/remaster-progress-one-hand.gif)

<details>
<summary>عرض التقدّم بالعربي</summary>

![تقدّم الريماستر 55%. المراحل الثلاث الأولى مكتملة، والرسم على DX12 بنسبة 90%، وتتبّع الأشعة 0%. إعادة ترجمة اللعبة بالكامل بحدود 5%.](.github/remaster-progress-one-hand-ar.gif)

</details>

9S with both hands raised · [English](.github/remaster-progress.gif) · [نسخة 9S بإيديه الثنتين مرفوعات](.github/remaster-progress-ar.gif)

**Full game recompile** (after the remaster: the whole game translated to C and rebuilt, for other platforms such as Android; you bring your own copy of the game)

- Done: the exe decompiled, the rendering layer and the main loop mapped, the main file formats read, and the new renderer (it goes over as it is)
- Left: every game function translated to C that builds and runs, indirect calls and vtables, the libraries inside the game (CRI video and audio, Wwise, Enlighten, Steam), and a platform layer (window, input, files, threads)

| Stage | What | Status |
|---|---|---|
| 0 | Proxy DLL that finds the game's rendering classes | 100% |
| 1 | Every call of the rendering layer hooked and counted, nothing changed | 100% |
| 2 | Textures, vertex / index / constant buffers (including the ones rewritten every frame), the game's own shaders and per-frame data copied to DX12. Tested in game, in gameplay, the title screen and the pause menu: every texture and buffer a frame uses has its DX12 copy, including the textures the game fills from the CPU (menus, movies) | 100% |
| 3 | Drawing on DX12. Real pipeline states (blend, rasterizer, depth, render target formats) build from the original shaders (303 in a gameplay session, 0 failed), every draw's bindings are found on DX12, and our own graphics queue runs one command list per frame with fences. Descriptor tables are built for every draw. On a test frame our engine records every pass of the frame itself (2000 to 4600 draws, nearly all of them, colour and depth, with tracked image states), replays the game's own clears and target copies, runs its compute dispatches (5 to 7 per frame) and its indirect draws, all on DX12. Pipeline states that failed on missing vertex inputs now build. Tested in game: the shadow maps match the game's on 99.96% of the pixels drawn after 1024 draws, and the scene depth on 90 to 98% (the small rest is at the edges, and a few draws are still being tracked down). An optional test mode now records every frame (off by default): about 1.7 microseconds per draw, 4 to 5.5 ms per frame at 2300 to 3000 draws, and the game stayed at about 60 fps in a 3.5 minute test. Known problem: in this mode the GPU sometimes hangs on the first scene after loading a save, and the cause is still being tracked down. Next: fix that hang, then the picture on screen from DX12 | 90% |
| 4 | Ray tracing, PBR, new HLSL Shader Model 6 shaders | 0% |

Also planned: an **unlocked frame rate** (the game clamps its speed to 1..2 for 60 fps; the engine will lower the clamp and set the frame limiter) and **native DLSS Frame Generation** (it needs motion vectors the game does not make, starting with camera vectors from depth).

To try it, build it (see below) and copy `engine\build\dinput8.dll` next to `NieRAutomata.exe`. Delete the file to remove it.

## Build from source

1. Clone with submodules: `git clone --recursive https://github.com/LuJhOn67/NieR-Remastered`
2. Get the DLSS SDK: `git clone https://github.com/NVIDIA/DLSS tools\dlss-sdk`
3. Install Visual Studio 2022 Build Tools, meson, ninja and glslang.
4. Run `dxvk-nier\build-msvc.bat`. The DLLs are written to `dxvk-nier\build.w64\src\d3d11\` and `...\dxgi\`.
5. The engine (optional): Visual Studio 2022 Build Tools with C++ and CMake, then run `engine\build.bat`. Output: `engine\build\dinput8.dll`.

## Credits and licenses

- [DXVK](https://github.com/doitsujin/dxvk) by Philip Rebohle and contributors, zlib license. `dxvk-nier` is a fork of it under the same license.
- NVIDIA DLSS SDK. `nvngx_dlss.dll` is redistributed under the NVIDIA RTX SDK license. DLSS is a trademark of NVIDIA Corporation.
- [Real-ESRGAN](https://github.com/xinntao/Real-ESRGAN) (BSD-3-Clause) and [DirectXTex texconv](https://github.com/microsoft/DirectXTex) (MIT) are used by the remaster tools. They are not included.
- The mod's own scripts are under the zlib license (see `LICENSE`).
- NieR:Automata is © SQUARE ENIX. This project is not affiliated with Square Enix, PlatinumGames or NVIDIA.

---

<div dir="rtl">

## العربية

**NieR Remastered** مود رسوميات للعبة **NieR:Automata** على ستيم، يعمل مع تحديث أكتوبر 2026 ومع نسخة يوليو 2021. يشغّل اللعبة على **Vulkan** عبر نسخة معدّلة من DXVK، ويضيف **DLSS (DLAA)** من NVIDIA، و**قائمة إعدادات داخل اللعبة**، و**توليد الإطارات (Frame Generation)**، مع أدوات **لإعادة رسم خامات العالم بالذكاء الاصطناعي**.

### المميزات

- **محرّك Vulkan**: نسخة معدّلة من [DXVK](https://github.com/doitsujin/dxvk) 3.1.1 بإضافات خاصة بـ NieR.
- **DLSS بوضع DLAA**: تنعيم الحواف بالدقة الأصلية، مع متجهات حركة الكاميرا والاهتزاز (Jitter) مضافة إلى اللعبة. الإعدادات المسبقة (Presets): J وK وL وM.
- **قائمة داخل اللعبة (Page Up)**: تشغيل DLSS وإطفاؤه، وتغيير الإعداد المسبق وتوليد الإطارات. لا تظهر إلا الخيارات التي يدعمها كرت الشاشة، وتُحفظ في `nier_mod.ini`.
- **توليد الإطارات 2x (كروت RTX 50)**: عبر NVIDIA Smooth Motion. تبقى اللعبة داخلياً على 60 إطاراً، فتعمل الأحداث والمشاهد السينمائية وألعاب الاختراق كما هي، وترى أنت 120 إطاراً.
- **أدوات الريماستر**: استخراج خامات البنايات والأشجار والعالم، وتكبيرها بالذكاء الاصطناعي (Real-ESRGAN)، ثم إعادة تحزيمها.
- **يعمل مع ReShade** بوضع Vulkan.
- إظلال محيطي بتتبّع الأشعة (RTAO) تجريبي، **مطفأ** افتراضياً.

### المتطلبات

- ويندوز 10 أو 11، ولعبة NieR:Automata على ستيم: تحديث أكتوبر 2026 أو تحديث يوليو 2021.
- كرت شاشة يدعم Vulkan 1.3.
- لـ DLSS: كرت NVIDIA RTX. ولتوليد الإطارات: كرت من سلسلة RTX 50.

### التثبيت

1. نزّل آخر ملف zip من صفحة [الإصدارات](../../releases) وفكّ ضغطه في أي مكان.
2. شغّل `install.bat`. يبحث عن اللعبة في مجلد ستيم الافتراضي، ويطلب منك مسارها إن لم يجدها. ويمكنك بدلاً من ذلك نسخ `d3d11.dll` و`dxgi.dll` و`nvngx_dlss.dll` و`dxvk.conf` يدوياً بجانب `NieRAutomata.exe`.
3. شغّل اللعبة واجعل **Anti-Aliasing على Off** في إعدادات الرسوميات، فـ DLSS يحل محله.
4. اضغط **Page Up** لفتح قائمة المود: **أعلى وأسفل** لاختيار السطر، و**يمين ويسار** لتغيير القيمة.

قد يظهر تقطيع خفيف في الدقائق الأولى أثناء تجهيز شيدرات Vulkan، ولا يتكرر.

**الإزالة:** شغّل `uninstall.bat`. يحذف ملفات المود ويعيد ما استبدله. وإن كنت قد نسخت الملفات يدوياً فاحذفها يدوياً.

### القائمة

| السطر | القيم |
|---|---|
| DLSS (DLAA) | تشغيل / إطفاء |
| Preset | Default، J، K، L، M |
| Frame Gen | Off أو 2x Smooth Motion (أعد تشغيل اللعبة بعد التغيير) |
| Status | بانتظار اللعب، يعمل، أطفئ Anti-Aliasing، خطأ |

### إضافات اختيارية

- **ReShade**: ثبّت [ReShade](https://reshade.me) على `NieRAutomata.exe` واختر **Vulkan**. تُطبَّق تأثيراته فوق صورة DLSS. وإن استخدمت تأثير إظلال محيطي مثل MXAO فلا تجمعه مع تأثير إظلال آخر.
- **لا يتوافق** مع أي مود يستبدل `d3d11.dll` أو `dxgi.dll`، مثل FAR وSpecial K وDXVK الأصلي.

### ريماستر الخامات (للمتقدمين)

الخامات المحسّنة **غير مرفقة**، فهي من أصول Square Enix وحجمها الكامل نحو 21 غيغابايت. تبنيها بنفسك من نسختك من اللعبة:

1. ثبّت Python 3.12، ثم نفّذ `pip install numpy pillow`.
2. ضع [Real-ESRGAN ncnn-vulkan](https://github.com/xinntao/Real-ESRGAN/releases) في `tools\realesrgan\x\`، و[texconv](https://github.com/microsoft/DirectXTex/releases) في `tools\texconv\`.
3. نفّذ أوامر الاستخراج والتكبير المكتوبة في القسم الإنجليزي، بالترتيب نفسه. التشغيل الأول يستغرق ساعات، وتُحفظ النتائج في `work\upscaled`.
4. انسخ محتويات `out\data` إلى `<game>\data`. تقدّم اللعبة الملفات المنفصلة على أرشيفاتها.

**حد الذاكرة:** تحجز اللعبة ذاكرة ثابتة لكل منطقة من العالم، فيوقف الريماستر غير المحدود اللعبة في المدينة برسالة `Ran out of memory while loading`، حتى مع مود Wolf's Limit Break. الحل: ابنِه بحد لا يكبر فيه أي ملف بأكثر من 25%، بإضافة `--budget 1.25` إلى أمر `remaster.py`.

### حزم خامات 4K (بأسلوب Special K)

الحزم التي تحمل ملفاتها اسم CRC32C للخامة الأصلية (`XXXXXXXX.dds`، مثل "4K AI Textures RePacked" على Nexus) تعمل دون تعديل ملفات اللعبة: يبدّل المود كل خامة لحظة إنشائها، فلا تستهلك الذاكرة الثابتة للعبة ولا تسبب `Ran out of memory`.

1. نفّذ `pip install crc32c`، ثم اربط الحزمة بنسختك من اللعبة (يقرأ ملفات CPK مباشرة، في دقائق): الأمر الأول في القسم الإنجليزي.
2. ضع الملفات المرتبطة في `<game>\nier_textures\` بأسمائها الجديدة (الأمر الثاني، `link_4k_pack.py`). إن كانت الحزمة واللعبة على القرص نفسه فالروابط لا تأخذ مساحة إضافية.
3. اختياري في `dxvk.conf`: يحدد `d3d11.nierTexturesMaxSize` أقصى حجم يُرفع لكل خامة. القيمة الافتراضية `2048`، أي ربع ذاكرة الـ 4K، ولا يُقرأ من القرص إلا ما يُرفع، فلا يحدث تقطيع أثناء التحميل. والقيمة `0` تعني بلا حد.

تُدعم خامات BC7 البديلة لأصول BC1 وBC3، ويُحترم اختيار اللعبة للألوان (sRGB).

### مشاكل معروفة

- يعرف DLSS حركة الكاميرا فقط لا حركة الشخصيات، فقد يظهر أثر خفيف خلف الشخصيات السريعة.
- يحتاج DLSS إطفاء Anti-Aliasing (MSAA) في اللعبة، والقائمة تنبّهك إن كان مشغّلاً.
- في صورة DX12 التجريبية (وضع اختبار المحرك)، تشغيل Anti-Aliasing (MSAA) في اللعبة يجعل الشاشة سوداء. رسّام DX12 لا يدعم MSAA بعد، فأبقِه مطفأً هناك. لم تُصلح بعد.
- لا يعمل LodMod (`xinput1_4.dll`) مع تحديث أكتوبر 2026، فإعداداته بلا أثر هناك.
- مع حزمة خامات 4K بالذكاء الاصطناعي من Nexus تظهر بعض المباني سوداء. تبيّن ذلك بالتجربة مع الحزمة وبدونها (المحرك وReShade وخاماتنا المكبّرة ليست السبب). لم نجد الملف المسبّب بعد.
- مع خاماتنا المكبّرة قد تظهر أرض الصحراء بلون واحد مسطّح ويمرّ فوقها شريط أبيض متحرك. لم تُصلح بعد.
  - **حل ممكن (غير مُجرَّب):** أخرج خامات أرض الصحراء الخاصة بمجموعتنا من `nier_textures` (انقلها إلى مجلد آخر) ثم العب في الصحراء مجدداً. إن زال الشريط الأبيض فهذه الملفات هي السبب، وإن بقي فالسبب ليس خامة (ربما شيدر أو ظل).
- قد تتحول الأشجار الصغيرة إلى اللون الأبيض بين حين وآخر، وتظهر في بعض النماذج «انفجارات رؤوس» (أشكال ممطوطة). شوهدت دون ReShade والمحرك يعمل. السبب غير معروف بعد: قد يكون خاماتنا المكبّرة (شفافية الأوراق) أو DXVK المعدَّل أو المحرك. لم تُصلح بعد.
- تومض بعض الخامات (فليكر)، وأحياناً باللون الأسود. شوهد ذلك بعد تحميل الحفظ مباشرة دون ReShade ثم اختفى وحده، وأُبلغ عنه مجدداً بعدها. السبب غير معروف بعد. لم تُصلح بعد.

### محرك NieR Recomp (قيد التطوير)

مجلد `engine/` بداية محرك رسم جديد للعبة: ملف `dinput8.dll` يُحمَّل داخل `NieRAutomata.exe`، ويعثر أثناء التشغيل عبر RTTI على طبقة الرسم في اللعبة (`Hw::cGraphicDeviceDx11` و`Hw::cGraphicContextDx11` و`Hw::cComputeContextDx11`)، وينقل عملها إلى **DirectX 12** خطوة بخطوة (ثم Vulkan). الهدف: الرسم بـ DX12، ثم تتبّع الأشعة، وشيدرات جديدة، وفتح الإطارات، وتوليد إطارات أصلي من DLSS.

نسخة تجريبية للمطورين **لا تغيّر الصورة بعد**: ما زالت اللعبة ترسم عبر DXVK المعدّل، والمحرك ينسخ مواردها إلى DX12 بجانبها ويتحقق منها، ويكتب سجلاً في `nier_engine\engine.log` داخل مجلد اللعبة. ويحتاج نحو 2 غيغابايت إضافية من ذاكرة كرت الشاشة (لنسخ DX12) وقليلاً من وقت المعالج كل إطار، دون أي تغيير مرئي بعد، فهو للمطورين فقط.

**التقدم**

**الريماستر** (محرك DX12 الخاص بنا تحت اللعبة الأصلية)

- 🟩🟩🟩🟩🟩🟩🟩🟩🟩🟩🟩⬜⬜⬜⬜⬜⬜⬜⬜⬜ **55%** المشروع كله
- 🟩🟩🟩🟩🟩🟩🟩🟩🟩🟩 100% المرحلة 0، الملف الوسيط
- 🟩🟩🟩🟩🟩🟩🟩🟩🟩🟩 100% المرحلة 1، المراقبة
- 🟩🟩🟩🟩🟩🟩🟩🟩🟩🟩 100% المرحلة 2، النسخ إلى DX12
- 🟩🟩🟩🟩🟩🟩🟩🟩🟩⬜ 90% المرحلة 3، الرسم بـ DX12
- ⬜⬜⬜⬜⬜⬜⬜⬜⬜⬜ 0% المرحلة 4، تتبّع الأشعة

**إعادة ترجمة اللعبة كاملة** (بعد الريماستر: ترجمة اللعبة كلها إلى C وإعادة بنائها لمنصات أخرى مثل أندرويد، ويحتاج كل لاعب نسخته الخاصة من اللعبة)

- 🟩⬜⬜⬜⬜⬜⬜⬜⬜⬜ **نحو 5%** (تقدير تقريبي)
- المنجز: تفكيك ملف اللعبة التنفيذي، وفهم طبقة الرسم والحلقة الرئيسية، وقراءة صيغ الملفات الأساسية، والمحرك الجديد (ينتقل كما هو)
- المتبقي: ترجمة كل دوال اللعبة إلى C قابلة للبناء والتشغيل، والاستدعاءات غير المباشرة والجداول الافتراضية (vtables)، والمكتبات المدمجة في اللعبة (CRI للفيديو والصوت، وWwise، وEnlighten، وSteam)، وطبقة المنصة (النافذة والتحكم والملفات والخيوط)

| المرحلة | العمل | الحالة |
|---|---|---|
| 0 | ملف DLL وسيط يعثر على فئات الرسم في اللعبة | 100% |
| 1 | مراقبة كل استدعاءات طبقة الرسم وعدّها، دون أي تغيير | 100% |
| 2 | نسخ الخامات والبفرات (ومنها التي تُعاد كتابتها كل إطار) وشيدرات اللعبة الأصلية والبيانات المتغيرة كل إطار إلى DX12. جُرّبت داخل اللعبة، في اللعب وشاشة العنوان وقائمة الإيقاف: لكل خامة وبفر يستخدمه الإطار نسخة على DX12، ومنها الخامات التي تملؤها اللعبة من المعالج (القوائم والفيديو) | 100% |
| 3 | الرسم بـ DX12: تُبنى حالات الرسم (Pipelines) بإعدادات اللعبة الحقيقية من شيدراتها الأصلية (303 في جلسة لعب، دون أي فشل)، وكل موارد الرسم موجودة على DX12، ويعمل طابور رسم خاص بقائمة أوامر لكل إطار مع أسوار التزامن (Fences). وتُبنى جداول الواصفات (Descriptors) لكل أمر رسم. وفي إطار الاختبار يسجّل محركنا بنفسه كل مراحل الإطار (من 2000 إلى 4600 أمر رسم، أي تقريباً كلها، ألوان وعمق مع تتبّع حالة كل صورة)، ويعيد مسح اللعبة ونسخها بين الصور، وينفّذ أوامر الحوسبة (من 5 إلى 7 كل إطار) وأوامر الرسم غير المباشرة، كل ذلك على DX12. وحالات الرسم التي كانت تفشل بسبب مدخلات رؤوس ناقصة صارت تُبنى. جُرّب داخل اللعبة: تطابق خرائط الظلال ما ترسمه اللعبة في 99.96% من البكسلات بعد 1024 أمر رسم، وعمق المشهد في 90% إلى 98% (والباقي الصغير عند الحواف، وبعض الأوامر لا نزال نتتبّعها). وصار هناك وضع تجريبي اختياري يسجّل كل إطار (مطفأ افتراضياً): نحو 1.7 ميكروثانية لكل أمر رسم، أي من 4 إلى 5.5 ملي ثانية للإطار عند 2300 إلى 3000 أمر رسم، وبقيت اللعبة عند نحو 60 إطاراً في الثانية في اختبار مدته 3 دقائق ونصف. مشكلة معروفة: في هذا الوضع يتعلّق كرت الشاشة أحياناً عند أول مشهد بعد تحميل الحفظ، ولا نزال نبحث عن السبب. التالي: إصلاح هذا التعليق، ثم عرض الصورة على الشاشة من DX12 | 90% |
| 4 | تتبّع الأشعة، والإضاءة الواقعية (PBR)، وشيدرات HLSL جديدة | 0% |

ومخطط أيضاً: **فتح الإطارات** (تحصر اللعبة سرعتها بين 1 و2 على أساس 60 إطاراً، وسيخفض المحرك هذا الحد ويضبط محدد الإطارات)، و**توليد إطارات أصلي من DLSS** (يحتاج متجهات حركة لا تنتجها اللعبة، والبداية بحركة الكاميرا من عمق المشهد).

للتجربة: ابنِ المحرك (انظر «البناء من المصدر») وانسخ `engine\build\dinput8.dll` بجانب `NieRAutomata.exe`. ولإزالته احذف الملف.

### البناء من المصدر

1. انسخ المستودع مع الوحدات الفرعية: `git clone --recursive https://github.com/LuJhOn67/NieR-Remastered`
2. نزّل DLSS SDK: `git clone https://github.com/NVIDIA/DLSS tools\dlss-sdk`
3. ثبّت Visual Studio 2022 Build Tools وmeson وninja وglslang.
4. شغّل `dxvk-nier\build-msvc.bat`، فتُكتب الملفات في `dxvk-nier\build.w64\src\d3d11\` و`...\dxgi\`.
5. المحرك (اختياري): Visual Studio 2022 Build Tools مع C++ وCMake، ثم شغّل `engine\build.bat`، فيُكتب `engine\build\dinput8.dll`.

### الحقوق والرخص

- [DXVK](https://github.com/doitsujin/dxvk) من Philip Rebohle والمساهمين برخصة zlib، و`dxvk-nier` نسخة معدّلة منه بالرخصة نفسها.
- DLSS SDK من NVIDIA، ويُوزَّع `nvngx_dlss.dll` وفق رخصة NVIDIA RTX SDK. وDLSS علامة تجارية لشركة NVIDIA.
- تستخدم أدوات الريماستر [Real-ESRGAN](https://github.com/xinntao/Real-ESRGAN) (BSD-3-Clause) و[texconv](https://github.com/microsoft/DirectXTex) (MIT)، وهي غير مرفقة.
- سكربتات المود وكود المحرك برخصة zlib (انظر `LICENSE`).
- لعبة NieR:Automata ملك SQUARE ENIX، وهذا المشروع غير تابع لها ولا لـ PlatinumGames أو NVIDIA.

</div>
