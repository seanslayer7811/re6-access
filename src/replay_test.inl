// Offline tests of the mod's text handling, prompt wording, picture menus and sounds. Given a log path,
// it also replays a 0.1 or 0.2 log through Announcer and prints what would be spoken.
#include <cstdio>
#include <fstream>
#include <functional>
static int Fail(const char* what) { printf("FAIL %s\n", what); return 1; }
int main(int argc, char** argv) {
    { wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp); dataDir = tmp; } // keep the test's log out of the project
    if (CleanText("<ICON BTN_LS> Select  <KEY 0> OK") != "Select OK") return Fail("CleanText");
    if (Speakable("<ICON BTN_LS> Select  <KEY 0> OK  <KEY 1> Back", "Select OK Back")) return Fail("legend filter");
    if (Speakable("12:30", "12:30")) return Fail("number filter");
    if (!Speakable("Set texture quality.", "Set texture quality.")) return Fail("plain text");
    if (SpeedSsml(L"Lock on & <go>", 60) != L"<speak><prosody rate=\"120%\">Lock on &amp; &lt;go&gt;</prosody></speak>") return Fail("speech speed SSML");
    // Subtitles carry the speaker's tag; menu text doesn't.
    if (!IsSubtitle("<CHAR 0>Dammit, it's locked.") || !IsSubtitle(" <CHAR 12>Leon! Helena! Are you OK?")) return Fail("subtitle seen");
    if (IsSubtitle("Get the key and go to the cathedral") || IsSubtitle("<ICON BTN_LS> Select")) return Fail("not a subtitle");
    // Which side an item is on, from the camera: identity view 5 m behind the player, looking down +Z.
    {
        GuideState g; g.view = true; g.V[0] = g.V[5] = g.V[10] = g.V[15] = 1; g.V[14] = 500; g.me = { 0, 0, 0 };
        float deg;
        if (!AngleTo(g, { 0, 0, 1000 }, deg) || fabsf(deg) > 0.01f) return Fail("angle ahead");
        if (!AngleTo(g, { 1000, 0, 0 }, deg) || fabsf(deg - 90) > 0.01f) return Fail("angle right");
        if (!AngleTo(g, { -700, 300, 700 }, deg) || fabsf(deg + 45) > 0.01f) return Fail("angle ahead left");
        if (!AngleTo(g, { 0, 0, -400 }, deg) || fabsf(fabsf(deg) - 180) > 0.01f) return Fail("angle behind");
        GuideState blind; if (AngleTo(blind, { 0, 0, 1000 }, deg)) return Fail("angle without a camera");
    }
    {
        // An options screen: 3 entries, values at +160h, choices at +16Ch (uIdOption11's layout).
        int opt = -1; for (int i = 0; i < kMenuCount; i++) if (!strcmp(kMenus[i].name, "uIdOption11")) opt = i;
        if (opt < 0) return Fail("options screen in table");
        static int w[0x178 / 4] = {};
        w[0x48 / 4] = 1; w[0x4C / 4] = 3; w[0x160 / 4 + 1] = 2; w[0x160 / 4 + 3 + 1] = 5;
        int v = -1, c = -1;
        if (!OptionChoice(opt, 1, w, 0x178 / 4, v, c) || v != 2 || c != 5) return Fail("options choice");
        if (MenuEntryText(opt, 1, w, 0x178 / 4) != "Item 2 of 3, choice 3 of 5") return Fail("options entry text");
    }
    if (OwnerWord("cSmEmDoorAutoAction") != "Door" || OwnerWord("uSm1095") != "") return Fail("owner word");
    // Item names are learned from the pickup line shown while a pickup prompt was up, and saved.
    {
        wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp); iniPath = std::wstring(tmp) + L"re6access-test.ini"; DeleteFileW(iniPath.c_str());
        BYTE fake[1]; std::vector<GroundItem> items{ { fake, { 100, 0, 0 }, 77, 1 } };
        WatchPickups(items, { 0, 0, 0 }, 1000); items.clear(); WatchPickups(items, { 0, 0, 0 }, 1200);
        LearnItemName("Item Slot", 1300); // no pickup prompt was up: not a name
        if (!ItemName(77).empty()) return Fail("name learned without a pickup prompt");
        pickupPromptAt = 1700;
        LearnItemName("Cemetery Key", 1800);
        if (ItemName(77) != "Cemetery Key") return Fail("item name learned");
        LearnItemName("Survival Knife", 2000); // shown by the HUD before the pickup
        items = { { fake, { 100, 0, 0 }, 78, 1 } };
        WatchPickups(items, { 0, 0, 0 }, 3000); items.clear(); WatchPickups(items, { 0, 0, 0 }, 3200);
        pickupPromptAt = 3300;
        LearnItemName("Item Slot", 3350);          // the item box isn't a name
        LearnItemName("Saving...", 3360);          // nor a notice
        LearnItemName("Survival Knife", 3500);     // nor a line the HUD keeps redrawing
        if (!ItemName(78).empty()) return Fail("HUD line learned as item name");
        itemNames.erase(78); pickedId = -1;
        itemNames.clear(); LoadItemNames();
        if (ItemName(77) != "Cemetery Key" || itemNames.size() != 1) return Fail("item names saved");
        // A pickup without a prompt up (the partner took it, or a restart cleared it) makes no sound.
        pickupPromptAt = 0; pickupSoundDue = 0;
        items = { { fake, { 100, 0, 0 }, 79, 1 } };
        WatchPickups(items, { 0, 0, 0 }, 5000); items.clear(); WatchPickups(items, { 0, 0, 0 }, 5200);
        if (pickupSoundDue) return Fail("pickup sound without a prompt");
        pickupPromptAt = 6000;
        items = { { fake, { 100, 0, 0 }, 77, 1 } };
        WatchPickups(items, { 0, 0, 0 }, 6100); items.clear(); WatchPickups(items, { 0, 0, 0 }, 6300);
        if (pickupSoundDue != 6300 || pickupSoundId != 77) return Fail("pickup sound of a named item at once");
        pickupSoundDue = 0;
        DeleteFileW(iniPath.c_str()); itemNames.clear();
    }
    // Button names, checked against the Prologue: the spinning ring (8000h) is X, the wake-up mash (4000h) is A.
    padStyle = PadXbox;
    if (QteButtons(0x8000) != "Press X" || QteButtons(0x4000) != "Press A" || QteButtons(0x4002) != "Press A" || QteButtons(0x1000) != "Press Y") return Fail("xbox names");
    if (QteButtons(0x400) != "Press LB" || QteButtons(0x100) != "Press LT" || QteButtons(0xA0000) != "Shake left stick left and right") return Fail("xbox shoulder and stick names");
    // The game's icons: 6xh is a mash, 3xh two buttons together, 4xh a single press.
    if (QteButtons(0x4000, 0x62) != "Mash A" || QteButtons(0x8000, 0x61) != "Mash X" || QteButtons(0x4000, 0x47) != "Press A") return Fail("mash names");
    if (QteButtons(0xC00, 0x35) != "Press LB and RB together" || QteButtons(0x300) != "Press LT and RT together" || QteButtons(0xF0000, 0x11) != "Rotate left stick") return Fail("two-button names");
    padStyle = PadPlayStation;
    if (QteButtons(0x8000) != "Press Square" || QteButtons(0x200) != "Press R2" || QteButtons(0x2000, 0x63) != "Mash Circle") return Fail("playstation names");
    padStyle = PadXbox;
    // Picture menu: a fake unit with a timer at +80h that ticks by itself and a cursor at +40h that moves
    // with presses. The cursor must be learned after three presses, the timer never.
    {
        wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp); iniPath = std::wstring(tmp) + L"re6access-test.ini"; DeleteFileW(iniPath.c_str());
        static BYTE unit[kMenuMaxBytes] = {};
        *(DWORD*)unit = kMenus[0].vtable; // a live unit starts with its class's vtable
        int& cursor = *(int*)(unit + 0x40); int& timer = *(int*)(unit + 0x80);
        menuThis[0] = unit;
        std::vector<std::string> said;
        DWORD press = 0, seen = 0; int key = 0, seenKey = 0; bool held = false;
        // Runs the event loop every 15 ms from t0 to t1; act(t) changes the unit like the game would. The
        // input thread only reports a press once its time has come.
        auto run = [&](DWORD t0, DWORD t1, std::function<void(DWORD)> act) {
            for (DWORD t = t0; t < t1; t += 15) {
                if (press && t >= press) { seen = press; seenKey = key; }
                act(t); menuSeen[0] = t;
                std::string s = UpdateMenus(t, seen, seenKey, held); if (!s.empty()) said.push_back(s);
            }
        };
        run(1000, 1900, [&](DWORD) { timer++; });                                 // quiet: the timer is ruled out
        // Three single Down presses. The second one is applied by the game 5 ms before the press is seen.
        press = 2000; key = 2; run(2000, 2900, [&](DWORD t) { timer++; if (t >= 2030) cursor = 1; });
        press = 3000; run(2900, 3900, [&](DWORD t) { timer++; if (t >= 2990) cursor = 2; });
        if (menus[0].cursor >= 0) return Fail("menu cursor learned too early");
        press = 4000; run(3900, 4900, [&](DWORD t) { timer++; if (t >= 4030) cursor = 3; });
        if (menus[0].cursor != 0x40) return Fail("menu cursor learned");
        if (said.size() != 1 || said[0] != "Item 4") return Fail("menu entry spoken once learned");
        // Holding Up: the game repeats the move; every step is spoken.
        press = 5000; key = 1; held = true;
        run(5000, 5800, [&](DWORD t) { timer++; if (t >= 5030) cursor = 2; if (t >= 5400) cursor = 1; });
        held = false; run(5800, 6600, [&](DWORD) { timer++; });
        if (said.size() != 3 || said[1] != "Item 3" || said[2] != "Item 2") return Fail("menu entries while held");
        // The screen closes: the unit is destroyed (vtable reset). Nothing more is spoken.
        *(DWORD*)unit = 0x01234567; cursor = 7; press = 6600; key = 6;
        run(6600, 7000, [&](DWORD) {});
        if (said.size() != 3 || menus[0].active) return Fail("menu after close");
        DeleteFileW(iniPath.c_str());
        // Start-up menus: count, lock bits and names from the list base.
        int chapter = -1, campaign = -1;
        for (int i = 0; i < kMenuCount; i++) { if (!strcmp(kMenus[i].name, "uIdStartUp1d")) chapter = i; if (!strcmp(kMenus[i].name, "uIdStartUp1c")) campaign = i; }
        if (chapter < 0 || campaign < 0) return Fail("start-up menus in table");
        static int words[0x200] = {};
        words[0x4C / 4] = 5; words[0x50 / 4] = 0x3; // five chapters, the first two unlocked
        if (MenuEntryText(chapter, 2, words, 0x200) != "Chapter 3 of 5, locked") return Fail("chapter entry locked");
        if (MenuEntryText(chapter, 1, words, 0x200) != "Chapter 2 of 5") return Fail("chapter entry");
        words[0x4C / 4] = 3; words[0x50 / 4] = 0x7;
        if (MenuEntryText(campaign, 0, words, 0x200) != "Leon campaign, 1 of 3") return Fail("campaign entry");
    }
    {
        // Sounds: a 24-bit 48 kHz file laid out like the pack (JUNK before "fmt ", a chunk after the data),
        // 0.2 s of silence, 0.1 s of tone at -20 dBFS, 0.3 s of silence. Out: 44.1 kHz stereo, the silence cut
        // to 10 ms before the tone, the tone brought to -6 dBFS.
        const int rate = 48000, lead = rate / 5, tone = rate / 10, tail = rate * 3 / 10, frames = lead + tone + tail;
        std::vector<BYTE> w;
        auto put = [&](const void* p, size_t n) { w.insert(w.end(), (const BYTE*)p, (const BYTE*)p + n); };
        auto u32 = [&](DWORD v) { put(&v, 4); }; auto u16 = [&](WORD v) { put(&v, 2); };
        put("RIFF", 4); u32(0); put("WAVE", 4);
        put("JUNK", 4); u32(28); for (int i = 0; i < 28; i++) w.push_back(0);
        put("fmt ", 4); u32(16); u16(1); u16(2); u32(rate); u32(rate * 6); u16(6); u16(24);
        put("data", 4); u32(frames * 6);
        for (int i = 0; i < frames; i++) {
            int v = i >= lead && i < lead + tone ? (int)(sinf(i * 0.2f) * 838860) : 0; // -20 dBFS
            for (int c = 0; c < 2; c++) { w.push_back((BYTE)v); w.push_back((BYTE)(v >> 8)); w.push_back((BYTE)(v >> 16)); }
        }
        put("bext", 4); u32(3); w.push_back(1); w.push_back(2); w.push_back(3); w.push_back(0);
        std::vector<short> out;
        if (!DecodeWav(w, out)) return Fail("wav decode");
        size_t n = out.size() / 2; short pk = 0; for (short s : out) pk = (std::max)(pk, (short)abs(s));
        if (n < 4400 || n > 5000) return Fail("wav trimmed to the tone"); // 0.1 s + 10 ms at 44.1 kHz = 4851
        if (pk < 15500 || pk > 16800) return Fail("wav levelled to -6 dBFS");
        if (abs(out[0]) > 100 || abs(out[1]) > 100) return Fail("wav starts just before the tone");
        // The pack itself, when it's beside the tests.
        int packFiles = 0;
        for (auto& files : kSfxFiles) for (const wchar_t* f : files) {
            if (!f) continue;
            std::ifstream in(std::wstring(L"sounds\\") + f, std::ios::binary); if (!in) continue;
            std::vector<BYTE> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (!DecodeWav(b, out) || out.size() < 2 * 4410) { wprintf(L"FAIL pack sound %s\n", f); return 1; }
            printf("sound %-24ls %.2f s\n", f, out.size() / 2.0 / kSfxRate); packFiles++;
        }
        if (packFiles && packFiles != 4) return Fail("pack sounds: some files missing");
        if (!AmmoName("9mm Ammo") || !AmmoName("12-Gauge Shells") || !AmmoName("Arrows") || AmmoName("Herb (Green)") || AmmoName("Hand Grenade")) return Fail("ammo names");
    }
    {
        // A subtitle and a notice shown together: only the notice is spoken, until subtitles are turned on.
        Announcer a; std::string say; bool intr = false;
        a.Feed(100000, "<CHAR 0>Dammit, it's locked.", 0, 0);
        a.Feed(100000, "Get the key and go to the cathedral", 0, 0);
        if (!a.Poll(101000, 0, say, intr) || say != "Get the key and go to the cathedral") return Fail("subtitle quiet");
        readSubtitles = true;
        Announcer b; b.Feed(200000, "<CHAR 1>Yeah. It could be chasing us!", 0, 0);
        if (!b.Poll(201000, 0, say, intr) || say.find("chasing us") == std::string::npos) return Fail("subtitle read when on");
        readSubtitles = false;
        // A text that blinks speaks once per 10 s; shown again right after a press, it speaks again.
        Announcer c;
        c.Feed(300000, "Press any button", 0, 0); if (!c.Poll(301000, 0, say, intr) || say != "Press any button") return Fail("text spoken once");
        c.Feed(302000, "Press any button", 0, 0); if (c.Poll(303000, 0, say, intr)) return Fail("blinking text repeated");
        c.Feed(304000, "Press any button", 0, 303900); if (!c.Poll(305000, 303900, say, intr)) return Fail("text after a press");
    }
    if (argc < 2) { printf("unit tests ok\n"); return 0; }
    std::ifstream in(argv[1]);
    struct Ev { DWORD tick; bool nav; std::string text; };
    std::vector<Ev> evs; std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        bool stamped = line.size() > 11 && isdigit((unsigned char)line[0]) && line[10] == ' ';
        if (!stamped) { if (!evs.empty() && !evs.back().nav) evs.back().text += "\n" + line; continue; }
        DWORD tick = strtoul(line.substr(0, 10).c_str(), nullptr, 10);
        std::string rest = line.substr(11);
        if (rest.rfind("INPUT ", 0) == 0) evs.push_back({ tick, true, rest });
        else if (rest.rfind("TEXT ", 0) == 0) { size_t p = rest.find(": "); evs.push_back({ tick, false, rest.substr(p + 2) }); }
    }
    Announcer a; DWORD nav = 0; size_t i = 0; int says = 0;
    if (evs.empty()) return Fail("no events");
    for (DWORD now = evs[0].tick; i < evs.size() || now < evs.back().tick + 1000; now += 15) {
        for (; i < evs.size() && evs[i].tick <= now; i++) {
            if (evs[i].nav) { nav = evs[i].tick; printf("%u %s\n", nav, evs[i].text.c_str()); }
            else a.Feed(evs[i].tick, evs[i].text, 0, nav);
        }
        std::string say; bool intr;
        if (a.Poll(now, nav, say, intr)) { printf("%u SAY%s %s\n", now, intr ? "!" : "", say.c_str()); says++; }
    }
    printf("utterances: %d\n", says);
    return 0;
}
