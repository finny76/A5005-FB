// Headless JUCE integration tests for DAW project state persistence, per-instance disk offload threshold,
// Project directory isolation, live duplicate-track claims, corrupt/missing file recovery, SettingsPanel
// hardware override isolation, and compact Settings layout bounds.
//
// Optional live-firmware check: set ASERIES_TEST_FW_DIR to a folder with 0475mst1.pgm (+ 0475slv1.pgm).
#include <juce_events/juce_events.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "AdcIn.h"
#include "PluginEditor.h"
#include "PluginProcessor.h"
#include "a4000.hpp"

namespace fs = std::filesystem;

namespace {

int g_fails = 0;
void check(bool ok, const std::string& what)
{
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_fails;
}

void set_env(const char* k, const char* v)
{
#if JUCE_WINDOWS
    _putenv_s(k, v ? v : "");
#else
    if (v && *v) setenv(k, v, 1);
    else unsetenv(k);
#endif
}

bool wait_until(std::function<bool()> pred, int timeout_ms = 5000)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

void write_synthetic_firmware(const juce::File& dir)
{
    dir.createDirectory();
    auto make_bin = [](const char* banner) {
        std::vector<uint8_t> img(0x800, 0);
        img[0] = 0x00; img[1] = 0x04; img[2] = 0x04; img[3] = 0x00;   // PC = 0x40400
        img[4] = 0x01; img[5] = 0x00; img[6] = 0x10; img[7] = 0x00;   // SP = 0x01001000
        img[0x400] = 0xAF; img[0x401] = 0xFE;                         // bra -2
        img[0x402] = 0x00; img[0x403] = 0x09;                         // nop
        std::memcpy(img.data() + 0x410, banner, std::strlen(banner));
        return img;
    };
    const auto master = make_bin("A4000 Synthetic Test");
    const auto slave = make_bin("A5000 Slave V1.0 Synthetic");
    dir.getChildFile("test_master.bin").replaceWithData(master.data(), master.size());
    dir.getChildFile("test_slave.bin").replaceWithData(slave.data(), slave.size());
}

// Synthetic SH-2 master firmware that writes `fdc_ctl` (e.g. 0xD1 motor-off or 0xE1 motor-on) to 0x00E00001
// and formats floppy sector (0, 0, 1) with fill byte 0x5A via DMAC ch0 + FDC 0x00E00003 whenever a floppy is present.
void write_dirty_floppy_firmware(const juce::File& dir, uint8_t fdc_ctl)
{
    dir.createDirectory();
    std::vector<uint8_t> img(0x800, 0);
    auto put16 = [&](size_t off, uint16_t v) { img[off] = uint8_t(v >> 8); img[off + 1] = uint8_t(v); };
    auto put32 = [&](size_t off, uint32_t v) {
        img[off] = uint8_t(v >> 24); img[off + 1] = uint8_t(v >> 16);
        img[off + 2] = uint8_t(v >> 8); img[off + 3] = uint8_t(v);
    };
    put32(0x000, 0x00040400);   // Reset PC
    put32(0x004, 0x01001000);   // Reset SP
    // Literal pool at 0x480..0x498 (PC-relative mov.l @(disp*4, PC), Rn)
    put32(0x480, 0x01000000);   // DRAM sector ID tuple [C=0, H=0, R=1, N=2]
    put32(0x484, 0x00000102);   // C=0, H=0, R=1, N=2
    put32(0x488, 0xFFFF86C0);   // SH7043A DMAC ch0 base (SAR/DAR/TCR/CHCR)
    put32(0x48C, 0x00E00003);   // FDC data register
    put32(0x490, 0x00001001);   // DMAC CHCR: DE=1, TE=0, RS=0, SM=1, DM=0, TS=0 (byte)
    put32(0x494, 0x00E00001);   // FDC control register
    // Code at 0x400:
    size_t pc = 0x400;
    auto emit_movl_lit = [&](int rn, size_t lit_off) {
        const size_t base = (pc + 4) & ~size_t(3);
        const size_t disp = (lit_off - base) / 4;
        put16(pc, uint16_t(0xD000 | (rn << 8) | (disp & 0xFF)));
        pc += 2;
    };
    auto emit16 = [&](uint16_t op) { put16(pc, op); pc += 2; };
    emit_movl_lit(1, 0x480);    // r1 = 0x01000000
    emit_movl_lit(2, 0x484);    // r2 = 0x00000102
    emit16(0x2122);             // mov.l r2, @r1  (DRAM[0..3] = {0,0,1,2})
    emit_movl_lit(3, 0x488);    // r3 = 0xFFFF86C0 (DMAC ch0)
    emit_movl_lit(4, 0x48C);    // r4 = 0x00E00003 (FDC data)
    emit_movl_lit(5, 0x490);    // r5 = 0x00001001 (CHCR)
    emit_movl_lit(6, 0x494);    // r6 = 0x00E00001 (FDC ctl)
    emit16(0x2312);             // mov.l r1, @r3        (SAR = 0x01000000)
    emit16(0x1341);             // mov.l r4, @(4, r3)   (DAR = 0x00E00003)
    emit16(0xE004);             // mov #4, r0
    emit16(0x1302);             // mov.l r0, @(8, r3)   (TCR = 4)
    emit16(0x1353);             // mov.l r5, @(12, r3)  (CHCR = 0x1001)
    emit16(uint16_t(0xE000 | fdc_ctl)); // mov #fdc_ctl, r0
    emit16(0x2600);             // mov.b r0, @r6        (fdc.control_w(fdc_ctl))
    // Issue FDC Format Track: 0x4D, 0x00 (drive 0/head 0), 0x02 (N=2, 512B), 0x01 (SC=1), 0x1B (GPL), 0x5A (fill)
    for (uint8_t b : {uint8_t(0x4D), uint8_t(0x00), uint8_t(0x02), uint8_t(0x01), uint8_t(0x1B), uint8_t(0x5A)}) {
        emit16(uint16_t(0xE000 | b));
        emit16(0x2400);         // mov.b r0, @r4
    }
    emit16(0xAFFE);             // bra -2 (halt loop)
    emit16(0x0009);             // nop
    static const char banner[] = "A4000 Synthetic Floppy Test";
    std::memcpy(img.data() + 0x500, banner, sizeof(banner) - 1);
    dir.getChildFile("test_master.bin").replaceWithData(img.data(), img.size());
}

void configure_fast_settings(aseries::Processor& p, const juce::File& fw_dir, bool a5000 = true, int simm = 0)
{
    aseries::Settings s = p.settings();
    s.fw_folder = fw_dir.getFullPathName();
    s.turbo_boot = false;
    s.a5000 = a5000;
    s.simm = simm;
    p.set_settings(s, true);
}

juce::Component* find_id(juce::Component& root, const juce::String& id)
{
    if (root.getComponentID() == id) return &root;
    for (int i = 0; i < root.getNumChildComponents(); ++i)
        if (auto* found = find_id(*root.getChildComponent(i), id)) return found;
    return nullptr;
}

void test_inline_disk_and_duplicate_track(const juce::File& fw_dir, const juce::File& work_dir)
{
    // 1. Inline DAW round-trip (default threshold = Never) & per-instance isolation
    juce::MemoryBlock inline_chunk;
    {
        aseries::Processor a;
        configure_fast_settings(a, fw_dir, false, 32);
        check(wait_until([&] { return a.running(); }), "instance A boots with synthetic firmware");
        check(a.state_threshold_mb() == aseries::kStateThresholdNever, "default threshold is Never");
        check(a.project_dir().isEmpty(), "default project_dir is empty");

        a.set_state_threshold_mb(68);
        const juce::File pdir = work_dir.getChildFile("proj_a");
        pdir.createDirectory();
        a.set_project_dir(pdir.getFullPathName());

        // Second fresh instance does NOT inherit A's threshold or project_dir
        aseries::Processor b;
        check(b.state_threshold_mb() == aseries::kStateThresholdNever, "threshold does not leak to new instance");
        check(b.project_dir().isEmpty(), "project_dir does not leak to new instance");

        // Switch A back to Never and save inline
        a.set_state_threshold_mb(aseries::kStateThresholdNever);
        a.getStateInformation(inline_chunk);
        const auto vt = juce::ValueTree::readFromData(inline_chunk.getData(), inline_chunk.getSize());
        check(vt.isValid() && vt.getProperty("state_mode").toString() == "inline", "Never mode saves state inline");
        const juce::var& bv = vt.getProperty("state_blob");
        check(bv.getBinaryData() != nullptr && bv.getBinaryData()->getSize() > 0, "inline chunk carries compressed state_blob");
        check(bool(vt.getProperty("a5000")) == false && int(vt.getProperty("simm")) == 32, "chunk records A4000 / 32 MB SIMM");
    }

    // Restore inline chunk into a processor whose global A-Series.settings is A5000 / 128 MB
    {
        aseries::Processor r;
        configure_fast_settings(r, fw_dir, true, 128);
        check(wait_until([&] { return r.running(); }), "global A5000 instance boots");
        r.setStateInformation(inline_chunk.getData(), int(inline_chunk.getSize()));
        check(wait_until([&] { return r.running(); }), "inline state restores cleanly");
        check(!r.active_a5000() && r.active_simm() == 32, "inline state overrides instance model/SIMM to A4000 / 32 MB");
        check(r.settings().a5000 && r.settings().simm == 128, "recalled override leaves global A-Series.settings untouched");
    }

    // 2. Live DAW Duplicate Track flow: Track A created fresh saves to disk -> Track B duplicates -> Track B mints new .asst
    const juce::File dup_dir = work_dir.getChildFile("proj_dup");
    dup_dir.createDirectory();
    {
        aseries::Processor track_a;
        configure_fast_settings(track_a, fw_dir, false, 0);
        check(wait_until([&] { return track_a.running(); }), "Track A boots fresh");
        track_a.set_state_threshold_mb(aseries::kStateThresholdAlways);
        track_a.set_project_dir(dup_dir.getFullPathName());

        juce::MemoryBlock chunk_a;
        track_a.getStateInformation(chunk_a);
        const auto vt_a = juce::ValueTree::readFromData(chunk_a.getData(), chunk_a.getSize());
        const juce::String file_a = vt_a.getProperty("state_file").toString();
        check(vt_a.getProperty("state_mode").toString() == "disk" && file_a.endsWith(".asst"),
              "Track A offloads state to .asst on disk");
        check(!vt_a.hasProperty("state_blob"), "disk mode omits inline state_blob");
        check(dup_dir.getChildFile(file_a).existsAsFile(), "Track A .asst exists on disk");

        // Calling set_project_dir with the same folder MUST preserve ActiveStateClaims ownership
        track_a.set_project_dir(dup_dir.getFullPathName());

        // Track B duplicates Track A while Track A is still alive in the same host process
        aseries::Processor track_b;
        track_b.setStateInformation(chunk_a.getData(), int(chunk_a.getSize()));
        check(wait_until([&] { return track_b.running(); }), "Track B restores from Track A's .asst");

        juce::MemoryBlock chunk_b;
        track_b.getStateInformation(chunk_b);
        const auto vt_b = juce::ValueTree::readFromData(chunk_b.getData(), chunk_b.getSize());
        const juce::String file_b = vt_b.getProperty("state_file").toString();
        check(vt_b.getProperty("state_mode").toString() == "disk" && file_b.endsWith(".asst"),
              "Track B saves to disk");
        check(file_b != file_a, "Live duplicate Track B mints a distinct .asst (even after Track A re-confirmed same project_dir)");
        check(dup_dir.getChildFile(file_a).existsAsFile() && dup_dir.getChildFile(file_b).existsAsFile(),
              "both Track A and Track B .asst files coexist on disk");

        // Same-instance repeated setStateInformation (disk -> same disk idempotency, then disk -> inline)
        track_a.setStateInformation(chunk_a.getData(), int(chunk_a.getSize()));
        check(wait_until([&] { return track_a.running(); }), "Track A reloads its own disk state idempotently");
        juce::MemoryBlock chunk_a2;
        track_a.getStateInformation(chunk_a2);
        const auto vt_a2 = juce::ValueTree::readFromData(chunk_a2.getData(), chunk_a2.getSize());
        check(vt_a2.getProperty("state_file").toString() == file_a, "same-instance reload keeps its own .asst filename");

        // Switching to a legacy ValueTree clears stale media and cold boots
        juce::ValueTree legacy("ASeries");
        legacy.setProperty("master", 0.5, nullptr);
        juce::MemoryBlock legacy_chunk;
        { juce::MemoryOutputStream mos(legacy_chunk, false); legacy.writeToStream(mos); }
        track_a.setStateInformation(legacy_chunk.getData(), int(legacy_chunk.getSize()));
        check(wait_until([&] { return track_a.running(); }), "legacy ValueTree without snapshot boots cleanly");
    }
}

void test_missing_dir_corrupt_and_need_firmware(const juce::File& fw_dir, const juce::File& work_dir)
{
    // 3. Missing/non-existent project_dir on getStateInformation: never creates directory, falls back inline
    const juce::File ghost_dir = work_dir.getChildFile("never_created_dir");
    {
        aseries::Processor p;
        configure_fast_settings(p, fw_dir, false, 0);
        check(wait_until([&] { return p.running(); }), "missing-dir test instance boots");
        p.set_state_threshold_mb(aseries::kStateThresholdAlways);
        p.set_project_dir(ghost_dir.getFullPathName());

        juce::MemoryBlock chunk;
        p.getStateInformation(chunk);
        const auto vt = juce::ValueTree::readFromData(chunk.getData(), chunk.getSize());
        check(!ghost_dir.exists(), "getStateInformation does NOT create missing project_dir");
        check(vt.getProperty("state_mode").toString() == "inline", "missing project_dir falls back inline");
        check(p.state_status().missing_dir_warn, "missing_dir_warn set on inline fallback");
    }

    // 4. Truncated gzip .asst on disk -> rejected before overriding inst_a5000_/inst_simm_ or claiming state_file_
    const juce::File corrupt_dir = work_dir.getChildFile("proj_corrupt");
    corrupt_dir.createDirectory();
    {
        aseries::Processor src;
        configure_fast_settings(src, fw_dir, false, 32);
        check(wait_until([&] { return src.running(); }), "corrupt-test source boots");
        src.set_state_threshold_mb(aseries::kStateThresholdAlways);
        src.set_project_dir(corrupt_dir.getFullPathName());
        juce::MemoryBlock chunk;
        src.getStateInformation(chunk);
        const auto vt = juce::ValueTree::readFromData(chunk.getData(), chunk.getSize());
        const juce::File asst = corrupt_dir.getChildFile(vt.getProperty("state_file").toString());
        juce::MemoryBlock gz;
        const bool loaded_gz = asst.loadFileAsData(gz);
        check(loaded_gz && gz.getSize() > 16, "corrupt-test loaded original gzip .asst");
        const bool truncated_ok = asst.replaceWithData(gz.getData(), gz.getSize() / 2);   // truncate gzip mid-stream
        check(truncated_ok && asst.existsAsFile(), "corrupt-test truncated .asst on disk");

        // Craft a chunk whose outer a5000/simm is A5000 / 128 MB so we can verify corrupt A4000 / 32 MB .asst does NOT override it
        juce::ValueTree modded = vt.createCopy();
        modded.setProperty("a5000", true, nullptr);
        modded.setProperty("simm", 128, nullptr);
        juce::MemoryBlock modded_chunk;
        { juce::MemoryOutputStream mos(modded_chunk, false); modded.writeToStream(mos); }

        aseries::Processor dst;
        configure_fast_settings(dst, fw_dir, true, 128);
        check(wait_until([&] { return dst.running(); }), "corrupt-test receiver boots");
        dst.setStateInformation(modded_chunk.getData(), int(modded_chunk.getSize()));
        check(wait_until([&] { return dst.running(); }), "corrupt .asst falls back to cold boot");
        check(dst.active_a5000() && dst.active_simm() == 128,
              "truncated gzip .asst does not override inst_a5000_/inst_simm_");
        const auto dst_st = dst.state_status();
        check(dst_st.state_file.isEmpty() && !dst_st.missing_file_warn,
              "truncated gzip .asst does not claim state_file_ (got file='" + dst_st.state_file.toStdString()
              + "', note='" + dst_st.note.toStdString() + "')");
    }

    // 5. Early-save preservation during NeedFirmware (both inline pending_state_ and unlocated missing_state_file_)
    {
        // Build a valid inline chunk first
        juce::MemoryBlock valid_inline;
        {
            aseries::Processor src;
            configure_fast_settings(src, fw_dir, false, 32);
            check(wait_until([&] { return src.running(); }), "NeedFirmware source boots");
            src.getStateInformation(valid_inline);
        }

        // Clear fw_folder globally so new instances land in NeedFirmware
        {
            aseries::Processor nf;
            aseries::Settings s = nf.settings();
            s.fw_folder.clear();
            nf.set_settings(s, true);
            check(wait_until([&] { return nf.status() == aseries::Processor::Status::NeedFirmware; }),
                  "processor enters NeedFirmware without fw_folder");

            // (a) Inline snapshot saved again during NeedFirmware is preserved untouched
            nf.setStateInformation(valid_inline.getData(), int(valid_inline.getSize()));
            check(wait_until([&] { return nf.status() == aseries::Processor::Status::NeedFirmware; }),
                  "NeedFirmware stays after inline setStateInformation");
            juce::MemoryBlock resaved;
            nf.getStateInformation(resaved);
            const auto vt = juce::ValueTree::readFromData(resaved.getData(), resaved.getSize());
            const juce::var& bv = vt.getProperty("state_blob");
            check(vt.getProperty("state_mode").toString() == "inline" && bv.getBinaryData() && bv.getBinaryData()->getSize() > 0,
                  "early save during NeedFirmware preserves inline pending_state_");

            // (b) Missing disk reference saved again during NeedFirmware preserves disk reference
            juce::ValueTree disk_ref("ASeries");
            disk_ref.setProperty("state_threshold_mb", aseries::kStateThresholdAlways, nullptr);
            disk_ref.setProperty("project_dir", ghost_dir.getFullPathName(), nullptr);
            disk_ref.setProperty("state_mode", "disk", nullptr);
            disk_ref.setProperty("state_file", "aseries-state-1122334455667788.asst", nullptr);
            juce::MemoryBlock ref_chunk;
            { juce::MemoryOutputStream mos(ref_chunk, false); disk_ref.writeToStream(mos); }

            nf.setStateInformation(ref_chunk.getData(), int(ref_chunk.getSize()));
            check(wait_until([&] { return nf.status() == aseries::Processor::Status::NeedFirmware; }),
                  "NeedFirmware stays after missing-file setStateInformation");
            juce::MemoryBlock ref_resaved;
            nf.getStateInformation(ref_resaved);
            const auto vt_ref = juce::ValueTree::readFromData(ref_resaved.getData(), ref_resaved.getSize());
            check(vt_ref.getProperty("state_mode").toString() == "disk"
                      && vt_ref.getProperty("state_file").toString() == "aseries-state-1122334455667788.asst",
                  "early save during NeedFirmware preserves unresolved missing_state_file_ reference");
        }
    }

    // 6. Missing-state recovery (set_project_dir pure + explicit recover_missing_state) & paused-audio restore
    const juce::File moved_dir = work_dir.getChildFile("proj_moved");
    moved_dir.createDirectory();
    {
        juce::MemoryBlock disk_chunk;
        juce::String saved_fname;
        {
            aseries::Processor src;
            configure_fast_settings(src, fw_dir, false, 32);
            check(wait_until([&] { return src.running(); }), "recovery source boots");
            src.set_state_threshold_mb(aseries::kStateThresholdAlways);
            src.set_project_dir(moved_dir.getFullPathName());
            src.getStateInformation(disk_chunk);
            const auto vt = juce::ValueTree::readFromData(disk_chunk.getData(), disk_chunk.getSize());
            saved_fname = vt.getProperty("state_file").toString();
            check(moved_dir.getChildFile(saved_fname).existsAsFile(), "recovery .asst created");
        }
        // Rewrite project_dir to a missing folder so initial recall cannot locate the .asst
        auto vt = juce::ValueTree::readFromData(disk_chunk.getData(), disk_chunk.getSize());
        vt.setProperty("project_dir", ghost_dir.getFullPathName(), nullptr);
        vt.setProperty("a5000", true, nullptr);
        vt.setProperty("simm", 0, nullptr);
        juce::MemoryBlock moved_chunk;
        { juce::MemoryOutputStream mos(moved_chunk, false); vt.writeToStream(mos); }

        aseries::Processor p;
        configure_fast_settings(p, fw_dir, true, 0);
        check(wait_until([&] { return p.running(); }), "recovery target boots");
        p.prepareToPlay(48000.0, 256);
        {
            juce::AudioBuffer<float> buf(2, 256);
            buf.clear();
            juce::MidiBuffer midi;
            p.processBlock(buf, midi);
        }
        p.setStateInformation(moved_chunk.getData(), int(moved_chunk.getSize()));
        check(wait_until([&] { return p.running(); }), "missing .asst falls back to cold boot");
        check(p.state_status().missing_file_warn && p.missing_state_file() == saved_fname,
              "missing_file_warn and missing_state_file recorded");

        // Background DAW auto-save while cold-booted MUST preserve unresolved disk reference and warning
        {
            juce::MemoryBlock auto_save;
            p.getStateInformation(auto_save);
            const auto avt = juce::ValueTree::readFromData(auto_save.getData(), auto_save.getSize());
            check(avt.getProperty("state_mode").toString() == "disk"
                      && avt.getProperty("state_file").toString() == saved_fname,
                  "getStateInformation preserves unresolved missing .asst reference even after cold boot");
            check(p.state_status().missing_file_warn && p.missing_state_file() == saved_fname,
                  "getStateInformation keeps missing_file_warn and missing_state_file_ intact");
        }

        // Clearing or picking a wrong folder MUST keep missing_state_file_ intact so the user can retry
        const juce::File wrong_dir = work_dir.getChildFile("proj_wrong");
        wrong_dir.createDirectory();
        p.set_project_dir({});
        check(p.state_status().missing_file_warn && p.missing_state_file() == saved_fname
                  && p.state_status().state_file == saved_fname,
              "clearing project_dir preserves missing_state_file_ for retry");
        p.set_project_dir(wrong_dir.getFullPathName());
        check(p.state_status().missing_file_warn && p.missing_state_file() == saved_fname && !p.can_recover_missing_state(),
              "picking a wrong folder preserves missing_state_file_ without false recovery");

        // Point project_dir at moved_dir: set_project_dir MUST stay pure (no silent reboot!)
        const uint64_t gen_before = p.engine_gen();
        p.set_project_dir(moved_dir.getFullPathName());
        check(p.engine_gen() == gen_before, "set_project_dir stays pure and does not silently reboot");
        check(p.can_recover_missing_state() && p.state_status().state_file == saved_fname,
              "can_recover_missing_state detects relocated .asst");

        // Explicit recover_missing_state restores A4000 / 32 MB snapshot and audio renders cleanly
        check(p.recover_missing_state(), "recover_missing_state succeeds");
        check(wait_until([&] { return p.running(); }), "recovered board reaches Running");
        check(!p.active_a5000() && p.active_simm() == 32 && !p.state_status().missing_file_warn,
              "recovered snapshot applies A4000 / 32 MB and clears missing_file_warn");
        {
            juce::AudioBuffer<float> buf(2, 256);
            buf.clear();
            juce::MidiBuffer midi;
            p.processBlock(buf, midi);
            check(!buf.hasBeenCleared(), "active processBlock clears JUCE AudioBuffer::isClear flag (prevents getMagnitude()==0 / VST3 kSilent)");
            bool all_finite = true;
            for (int c = 0; c < 2; ++c)
                for (int i = 0; i < 256; ++i)
                    if (!std::isfinite(buf.getSample(c, i))) all_finite = false;
            check(all_finite, "post-recovery processBlock produces finite audio");
        }
    }

    // 7. Offline bounce determinism (> 200 ms restore pause), full malformed volume clamping,
    //    active-Audio-In NaN/Inf recovery across 44.1-192 kHz, and boot_main vs prepareToPlay(192k, 4096) race.
    {
        juce::MemoryBlock snap;
        {
            aseries::Processor src;
            configure_fast_settings(src, fw_dir, false, 0);
            check(wait_until([&] { return src.running(); }), "offline-test source boots");
            src.getStateInformation(snap);
        }

        // (a) Full malformed volume clamping: -1e6, +1e6, -Inf, +Inf, NaN
        {
            aseries::Processor vc;
            configure_fast_settings(vc, fw_dir, false, 0);
            check(wait_until([&] { return vc.running(); }), "volume-clamp target ready");
            const double bad_vals[5] = {
                -1e6, 1e6,
                -std::numeric_limits<double>::infinity(),
                std::numeric_limits<double>::infinity(),
                std::numeric_limits<double>::quiet_NaN()
            };
            const double exp_m[5] = {0.0, 1.0, 0.7, 0.7, 0.7};
            const double exp_r[5] = {0.0, 1.0, 0.5, 0.5, 0.5};
            for (int k = 0; k < 5; ++k) {
                vc.master_vol = 0.7;
                vc.rec_vol = 0.5;
                auto vt = juce::ValueTree::readFromData(snap.getData(), snap.getSize());
                vt.setProperty("master", bad_vals[k], nullptr);
                vt.setProperty("rec", bad_vals[k], nullptr);
                juce::MemoryBlock mb;
                { juce::MemoryOutputStream mos(mb, false); vt.writeToStream(mos); }
                vc.setStateInformation(mb.getData(), int(mb.getSize()));
                check(wait_until([&] { return vc.running(); }), "volume-clamp restore completes");
                check(vc.master_vol.load() == exp_m[k] && vc.rec_vol.load() == exp_r[k],
                      "setStateInformation clamps/sanitizes malformed volume case " + std::to_string(k));
            }
            // Direct NaN atomic write before processBlock still yields finite output
            vc.prepareToPlay(48000.0, 128);
            vc.master_vol = std::numeric_limits<double>::quiet_NaN();
            vc.rec_vol = std::numeric_limits<double>::quiet_NaN();
            juce::AudioBuffer<float> buf(2, 128);
            buf.clear();
            juce::MidiBuffer midi;
            vc.processBlock(buf, midi);
            bool ok_fin = true;
            for (int c = 0; c < 2; ++c)
                for (int i = 0; i < 128; ++i)
                    if (!std::isfinite(buf.getSample(c, i))) ok_fin = false;
            check(ok_fin, "processBlock remains finite even if master_vol/rec_vol atomics hold NaN");
        }

        // (b) Non-vacuous Audio In NaN / +/-Inf sanitization recovery across 44.1-192 kHz
        //     plus boot_main vs prepareToPlay(192000, 4096) race and processBlockBypassed/releaseResources lifecycle.
        {
            // Verify Processor's non-finite sanitization prevents AdcIn FIR poisoning across all 4 rates:
            // feed {NaN, +Inf, -Inf} through the same finite sanitization + AdcIn followed by 1 kHz -6 dBFS sine
            // and verify post-NaN sine RMS matches a clean reference within 0.1 dB.
            constexpr double kTwoPi = 6.28318530717958647692;
            for (double fs : {44100.0, 48000.0, 96000.0, 192000.0}) {
                aseries::AdcIn adc_clean, adc_bad;
                adc_clean.prepare(fs);
                adc_bad.prepare(fs);
                const int n_bad = 64, n_tone = int(std::lround(fs * 0.05));
                std::vector<float> z(size_t(n_bad), 0.0f), bad(size_t(n_bad), 0.0f), tone(size_t(n_tone), 0.0f);
                bad[0] = std::numeric_limits<float>::quiet_NaN();
                bad[1] = std::numeric_limits<float>::infinity();
                bad[2] = -std::numeric_limits<float>::infinity();
                for (int i = 0; i < n_bad; ++i) bad[size_t(i)] = std::isfinite(bad[size_t(i)]) ? bad[size_t(i)] : 0.0f;
                for (int i = 0; i < n_tone; ++i) tone[size_t(i)] = float(0.5 * std::sin(kTwoPi * 1000.0 * double(i) / fs));
                std::vector<int16_t> out_clean, out_bad;
                adc_clean.process(z.data(), z.data(), n_bad, 1.0f, out_clean);
                adc_bad.process(bad.data(), bad.data(), n_bad, 1.0f, out_bad);
                out_clean.clear();
                out_bad.clear();
                adc_clean.process(tone.data(), tone.data(), n_tone, 1.0f, out_clean);
                adc_bad.process(tone.data(), tone.data(), n_tone, 1.0f, out_bad);
                double sq_c = 0.0, sq_b = 0.0;
                for (size_t i = 0; i < std::min(out_clean.size(), out_bad.size()); ++i) {
                    sq_c += double(out_clean[i]) * double(out_clean[i]);
                    sq_b += double(out_bad[i]) * double(out_bad[i]);
                }
                const double rms_diff_db = std::fabs(10.0 * std::log10((sq_b + 1e-12) / (sq_c + 1e-12)));
                check(out_clean.size() == out_bad.size() && sq_c > 1e6 && rms_diff_db < 0.1,
                      "sanitized Audio In recovers cleanly from NaN/+Inf/-Inf within 0.1 dB at " + std::to_string(int(fs)) + " Hz");
            }

            aseries::Processor ain;
            configure_fast_settings(ain, fw_dir, false, 0);
            check(wait_until([&] { return ain.running(); }), "Audio-In test instance boots");
            if (auto* in_bus = ain.getBus(true, 0)) in_bus->enable(true);
            check(ain.getBus(true, 0) && ain.getBus(true, 0)->isEnabled(), "Audio In stereo bus enabled for non-vacuous test");
            ain.rec_vol = 0.5;   // unity gain
            ain.master_vol = 0.7;
            // Boot-vs-prepareToPlay(192000, 4096) race: call prepareToPlay while Booting right after setStateInformation
            ain.setStateInformation(snap.getData(), int(snap.getSize()));
            ain.prepareToPlay(192000.0, 4096);
            check(wait_until([&] { return ain.running(); }), "boot_main completes after concurrent prepareToPlay(192k, 4096)");
            ain.rec_vol = 0.5;
            bool all_finite = true;
            for (double fs : {44100.0, 48000.0, 96000.0, 192000.0}) {
                ain.prepareToPlay(fs, 4096);
                for (int bs : {1, 7, 64, 512, 4096}) {
                    juce::AudioBuffer<float> buf(2, bs);
                    buf.clear();
                    buf.setSample(0, 0, std::numeric_limits<float>::quiet_NaN());
                    if (bs >= 2) buf.setSample(1, 1, std::numeric_limits<float>::infinity());
                    if (bs >= 3) buf.setSample(0, 2, -std::numeric_limits<float>::infinity());
                    juce::MidiBuffer midi;
                    ain.processBlock(buf, midi);
                    for (int c = 0; c < 2; ++c)
                        for (int i = 0; i < bs; ++i)
                            if (!std::isfinite(buf.getSample(c, i))) all_finite = false;
                }
                // Verify processBlockBypassed + un-bypass + releaseResources/prepareToPlay lifecycle
                juce::AudioBuffer<float> bp(2, 128), ref_dry(2, 128);
                for (int i = 0; i < 128; ++i) {
                    const float s = float(0.25 * std::sin(kTwoPi * 440.0 * double(i) / fs));
                    bp.setSample(0, i, s);
                    bp.setSample(1, i, -s);
                    ref_dry.setSample(0, i, s);
                    ref_dry.setSample(1, i, -s);
                }
                juce::MidiBuffer midi;
                ain.processBlockBypassed(bp, midi);
                bool bypass_ok = true;
                for (int c = 0; c < 2; ++c)
                    for (int i = 0; i < 128; ++i) {
#if JucePlugin_IsSynth
                        if (bp.getSample(c, i) != 0.0f) bypass_ok = false;
#else
                        if (bp.getSample(c, i) != ref_dry.getSample(c, i)) bypass_ok = false;
#endif
                    }
                check(bypass_ok, "processBlockBypassed matches contract (FX dry passthrough / Synth silence) at " + std::to_string(int(fs)) + " Hz");
                ain.releaseResources();
                ain.prepareToPlay(fs, 256);
                juce::AudioBuffer<float> sil(2, 256);
                sil.clear();
                ain.processBlock(sil, midi);
                for (int c = 0; c < 2; ++c)
                    for (int i = 0; i < 256; ++i)
                        if (!std::isfinite(sil.getSample(c, i))) all_finite = false;
            }
            check(all_finite, "enabled Audio In (unity gain) at 44.1-192 kHz with NaN/+Inf/-Inf, bypass, and re-prepare stays finite");
        }

        // (d) Dirty-floppy writeback in getStateInformation() with realistic V1.50 FDC control values:
        //     0xD1 (motor off: ctl & 0x30 == 0x10) and 0xE1 (motor spin-down: ctl & 0x30 == 0x20).
        for (uint8_t ctl_val : {uint8_t(0xD1), uint8_t(0xE1)}) {
            const juce::File fdir = work_dir.getChildFile(ctl_val == 0xD1 ? "fw_fdc_d1" : "fw_fdc_e1");
            write_dirty_floppy_firmware(fdir, ctl_val);
            const juce::File img_file = work_dir.getChildFile(ctl_val == 0xD1 ? "floppy_d1.img" : "floppy_e1.img");
            std::vector<uint8_t> blank_fd(1440u * 1024u, 0x00);
            img_file.replaceWithData(blank_fd.data(), blank_fd.size());

            aseries::Processor fp;
            configure_fast_settings(fp, fdir, false, 0);
            check(wait_until([&] { return fp.running(); }), "dirty-floppy test instance boots");
            fp.insert_floppy(img_file);
            fp.set_settings(fp.settings(), true);   // reboot with floppy already inserted so synthetic FW formats sector 0
            check(wait_until([&] { return fp.running(); }), "dirty-floppy reboot completes");
            // Run a short audio block so the synthetic SH-2 CPU executes the FDC format sequence
            fp.prepareToPlay(44100.0, 256);
            juce::AudioBuffer<float> fbuf(2, 256);
            fbuf.clear();
            juce::MidiBuffer fmidi;
            fp.processBlock(fbuf, fmidi);

            juce::MemoryBlock fchunk;
            fp.getStateInformation(fchunk);
            juce::MemoryBlock disk_after;
            const bool read_ok = img_file.loadFileAsData(disk_after);
            const bool sector_written = read_ok && disk_after.getSize() == blank_fd.size()
                                     && static_cast<const uint8_t*>(disk_after.getData())[0] == 0x5A
                                     && static_cast<const uint8_t*>(disk_after.getData())[511] == 0x5A;
            check(sector_written,
                  std::string("getStateInformation atomically writes dirty floppy with FDC control 0x")
                      + (ctl_val == 0xD1 ? "D1 (motor off)" : "E1 (motor spin-down)"));
        }

        // (c) Offline bounce determinism across > 200 ms wall-clock pause (verifies keeper_main never steals offline cycles)
        auto run_offline_pass = [&](int pause_ms, std::vector<float>& audio_out, juce::MemoryBlock& end_state) {
            aseries::Processor off;
            configure_fast_settings(off, fw_dir, true, 0);
            check(wait_until([&] { return off.running(); }), "offline pass target ready");
            off.setNonRealtime(true);
            off.prepareToPlay(48000.0, 256);
            off.setStateInformation(snap.getData(), int(snap.getSize()));
            if (pause_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(pause_ms));
            audio_out.clear();
            for (int blk = 0; blk < 4; ++blk) {
                juce::AudioBuffer<float> buf(2, 256);
                buf.clear();
                juce::MidiBuffer midi;
                if (blk == 0) midi.addEvent(juce::MidiMessage::noteOn(1, 60, juce::uint8(100)), 0);
                if (blk == 2) midi.addEvent(juce::MidiMessage::noteOff(1, 60), 64);
                off.processBlock(buf, midi);
                for (int i = 0; i < 256; ++i) {
                    audio_out.push_back(buf.getSample(0, i));
                    audio_out.push_back(buf.getSample(1, i));
                }
            }
            check(off.running(), "offline processBlock waited deterministically for restored engine");
            off.getStateInformation(end_state);
        };
        std::vector<float> off_a, off_b;
        juce::MemoryBlock state_a, state_b;
        run_offline_pass(0, off_a, state_a);
        run_offline_pass(220, off_b, state_b);
        const auto vta = juce::ValueTree::readFromData(state_a.getData(), state_a.getSize());
        const auto vtb = juce::ValueTree::readFromData(state_b.getData(), state_b.getSize());
        const auto* ba = vta.getProperty("state_blob").getBinaryData();
        const auto* bb = vtb.getProperty("state_blob").getBinaryData();
        check(off_a == off_b && ba && bb && *ba == *bb,
              "offline bounce with 220 ms pause produces bit-identical audio AND identical board state snapshot");
    }

    // 8. Concurrent RT audio + MIDI Note-On/Note-Off during live getStateInformation() & setStateInformation()
    //    at both n = 256 (48 kHz) and large DAW buffer n = 4096 (44.1 kHz, 93 ms block period).
    for (int mode = 0; mode < 2; ++mode) {
        const double fs = mode == 0 ? 48000.0 : 44100.0;
        const int bs = mode == 0 ? 256 : 4096;
        const int sleep_ms = mode == 0 ? 4 : 40;
        aseries::Processor live;
        configure_fast_settings(live, fw_dir, false, 0);
        check(wait_until([&] { return live.running(); }), "concurrent RT test instance boots");
        live.prepareToPlay(fs, bs);

        std::atomic<bool> stop_rt{false};
        std::atomic<bool> rt_all_finite{true};
        std::atomic<int> rt_blocks{0};
        std::thread rt([&] {
            juce::AudioBuffer<float> buf(2, bs);
            juce::MidiBuffer midi;
            int step = 0;
            while (!stop_rt.load(std::memory_order_relaxed)) {
                buf.clear();
                midi.clear();
                if ((step & 3) == 0) midi.addEvent(juce::MidiMessage::noteOn(1, 60, juce::uint8(100)), 0);
                if ((step & 3) == 2) midi.addEvent(juce::MidiMessage::noteOff(1, 60), bs / 2);
                live.processBlock(buf, midi);
                for (int c = 0; c < 2; ++c)
                    for (int i = 0; i < bs; ++i)
                        if (!std::isfinite(buf.getSample(c, i))) rt_all_finite.store(false, std::memory_order_relaxed);
                rt_blocks.fetch_add(1, std::memory_order_relaxed);
                ++step;
                std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
            }
        });

        check(wait_until([&] { return rt_blocks.load() >= 3; }), "RT audio thread runs live blocks (bs=" + std::to_string(bs) + ")");
        juce::MemoryBlock live_snap;
        live.getStateInformation(live_snap);
        check(live_snap.getSize() > 0, "live getStateInformation succeeds under active RT audio + MIDI (bs=" + std::to_string(bs) + ")");
        live.setStateInformation(live_snap.getData(), int(live_snap.getSize()));
        check(wait_until([&] { return live.running(); }), "live setStateInformation restores under active RT audio + MIDI (bs=" + std::to_string(bs) + ")");
        const int blocks_after = rt_blocks.load();
        check(wait_until([&] { return rt_blocks.load() >= blocks_after + 2; }), "RT audio thread continues after restore (bs=" + std::to_string(bs) + ")");
        stop_rt.store(true, std::memory_order_relaxed);
        rt.join();
        check(rt_all_finite.load(), "all live RT audio samples across save and restore remain finite (bs=" + std::to_string(bs) + ")");
    }
}

void test_settings_panel_isolation_and_layout(const juce::File& fw_dir)
{
    aseries::Processor proc;
    configure_fast_settings(proc, fw_dir, true, 128);
    check(wait_until([&] { return proc.running(); }), "SettingsPanel test instance boots as A5000 / 128 MB");

    // Override instance to A4000 / 32 MB via setStateInformation (without changing global A-Series.settings)
    juce::ValueTree ov("ASeries");
    ov.setProperty("a5000", false, nullptr);
    ov.setProperty("simm", 32, nullptr);
    juce::MemoryBlock ov_chunk;
    { juce::MemoryOutputStream mos(ov_chunk, false); ov.writeToStream(mos); }
    proc.setStateInformation(ov_chunk.getData(), int(ov_chunk.getSize()));
    check(wait_until([&] { return proc.running(); }), "overridden instance boots as A4000 / 32 MB");
    check(!proc.active_a5000() && proc.active_simm() == 32, "instance override is A4000 / 32 MB");
    check(proc.settings().a5000 && proc.settings().simm == 128, "global settings remain A5000 / 128 MB");

    aseries::SettingsPanel panel(proc);
    auto* dac = dynamic_cast<juce::ToggleButton*>(find_id(panel, "dac_model"));
    auto* machine = dynamic_cast<juce::ComboBox*>(find_id(panel, "machine"));
    auto* simm_label = find_id(panel, "simm_label");
    auto* simm = dynamic_cast<juce::ComboBox*>(find_id(panel, "simm"));
    auto* thresh_label = find_id(panel, "state_thresh_label");
    auto* thresh = dynamic_cast<juce::ComboBox*>(find_id(panel, "state_thresh"));
    auto* pdir_label = find_id(panel, "project_dir_label");
    auto* pdir_path = find_id(panel, "project_dir_path");
    auto* pdir_choose = find_id(panel, "project_dir_choose");
    auto* pdir_clear = find_id(panel, "project_dir_clear");
    check(dac && machine && simm_label && simm && thresh_label && thresh && pdir_label && pdir_path && pdir_choose && pdir_clear,
          "all SettingsPanel state controls exist");
    if (!dac || !machine || !simm_label || !simm || !thresh_label || !thresh || !pdir_label || !pdir_path || !pdir_choose || !pdir_clear)
        return;

    // Toggling dac_model must NOT overwrite global a5000 / simm
    check(machine->getSelectedId() == 2 && simm->getSelectedId() == 33, "SettingsPanel shows overridden A4004 / 36 MB");
    dac->setToggleState(!dac->getToggleState(), juce::sendNotificationSync);
    check(proc.settings().a5000 && proc.settings().simm == 128,
          "toggling dac_model leaves global a5000/simm untouched");

    // DAW auto-save (getStateInformation) must NOT bump ui_state_seq or wipe unapplied SettingsPanel folder edits
    auto* scsi_path = dynamic_cast<juce::Label*>(find_id(panel, "scsi_folder_path"));
    check(scsi_path != nullptr, "scsi_folder_path label exists");
    if (scsi_path) {
        const uint32_t seq_before_save = proc.ui_state_seq();
        scsi_path->setText("/tmp/unapplied_user_edit", juce::dontSendNotification);
        juce::MemoryBlock auto_save_chunk;
        proc.getStateInformation(auto_save_chunk);
        check(proc.ui_state_seq() == seq_before_save, "getStateInformation does not bump ui_state_seq");
        check(scsi_path->getText() == "/tmp/unapplied_user_edit",
              "unapplied folder display survives getStateInformation");
    }

    // 8 MB SIMM snapshot displays cleanly without clamping and is preserved when changing machine
    {
        juce::ValueTree ov8("ASeries");
        ov8.setProperty("a5000", false, nullptr);
        ov8.setProperty("simm", 8, nullptr);
        juce::MemoryBlock ov8_chunk;
        { juce::MemoryOutputStream mos(ov8_chunk, false); ov8.writeToStream(mos); }
        proc.setStateInformation(ov8_chunk.getData(), int(ov8_chunk.getSize()));
        check(wait_until([&] { return proc.running(); }), "8 MB SIMM override boots");
        panel.load();
        check(simm->getSelectedId() == 0 && simm->getText().contains("12 MB"), "8 MB SIMM shown via custom text (id=0)");
        machine->setSelectedId(1, juce::sendNotificationSync);
        check(proc.active_a5000() && proc.active_simm() == 8, "changing machine preserves 8 MB SIMM when simm id == 0");
        check(wait_until([&] { return proc.running(); }), "rebooted A5005 / 8 MB reaches Running");
        // Restore A4004 / 32 MB for the next assertion
        proc.setStateInformation(ov_chunk.getData(), int(ov_chunk.getSize()));
        check(wait_until([&] { return proc.running(); }), "restored A4004 / 32 MB before machine reboot check");
        panel.load();
    }

    // Selecting A5005 (matching global, differing from overridden active A4004) triggers reboot
    const uint64_t gen_before = proc.engine_gen();
    machine->setSelectedId(1, juce::sendNotificationSync);
    check(proc.engine_gen() > gen_before && proc.active_a5000(), "selecting A5005 from overridden A4004 triggers reboot");
    check(wait_until([&] { return proc.running(); }), "rebooted A5005 reaches Running");

    // Compact layout geometry checks at W = 720, W = 702 (scrollbar), W = 650 (wrapped), and W = 560 (wrapped)
    auto check_layout = [&](int w, bool expect_inline) {
        panel.setSize(w, 1200);
        panel.resized();
        const auto sl = simm_label->getBounds(), sc = simm->getBounds();
        const auto tl = thresh_label->getBounds(), tc = thresh->getBounds();
        const auto pl = pdir_label->getBounds(), pp = pdir_path->getBounds();
        const auto pc = pdir_choose->getBounds(), px = pdir_clear->getBounds();
        const std::string tag = "[W=" + std::to_string(w) + "] ";
        if (expect_inline) {
            check(sc.getY() == tl.getY() && tl.getY() == tc.getY(), tag + "simm and state_thresh share one row");
            check(sc.getWidth() == 182 && tl.getWidth() == 118 && tc.getWidth() >= 200,
                  tag + "inline row widths match layout geometry");
            check(!sl.intersects(sc) && !sc.intersects(tl) && !tl.intersects(tc),
                  tag + "zero horizontal overlaps on combined row");
        } else {
            check(tl.getY() > sc.getBottom() && tl.getY() == tc.getY(), tag + "state_thresh wraps cleanly below simm");
            check(tl.getX() == sl.getX() && tc.getWidth() > 200, tag + "wrapped state_thresh aligns cleanly");
        }
        check(pl.getY() > tc.getBottom() && pl.getY() == pp.getY() && pp.getY() == pc.getY() && pc.getY() == px.getY(),
              tag + "Project directory row aligned cleanly below threshold");
        check(pp.getWidth() >= 200 && pc.getWidth() == 84 && px.getWidth() == 60,
              tag + "Project directory path/button widths valid");
        check(!pl.intersects(pp) && !pp.intersects(pc) && !pc.intersects(px),
              tag + "zero overlaps on Project directory row");
    };
    check_layout(720, true);
    check_layout(702, true);
    check_layout(650, false);
    check_layout(560, false);
}

void test_library_folder_settings(const juce::File& fw_dir, const juce::File& work_dir)
{
    const juce::File lib_legacy = work_dir.getChildFile("lib_legacy");
    const juce::File lib_fallback = work_dir.getChildFile("lib_fallback");
    const juce::File lib_new = work_dir.getChildFile("lib_new");
    const juce::File lib_ext = work_dir.getChildFile("lib_ext");
    const juce::File scsi_staged = work_dir.getChildFile("scsi_staged");
    lib_legacy.createDirectory();
    lib_fallback.createDirectory();
    lib_new.createDirectory();
    lib_ext.createDirectory();
    scsi_staged.createDirectory();
    // Seed files so lib_legacy row 0 ("same.wav") collides with lib_new row 1 ("a_first.wav" is row 0).
    lib_legacy.getChildFile("same.wav").replaceWithData("RIFF", 4);
    lib_new.getChildFile("a_first.wav").replaceWithData("RIFF", 4);
    lib_new.getChildFile("same.wav").replaceWithData("RIFF", 4);
    lib_ext.getChildFile("ext_only.wav").replaceWithData("RIFF", 4);

    auto write_legacy_settings = [&](const char* key, const juce::String& val) {
        const juce::File sf = aseries::Processor::settings_dir().getChildFile("A-Series.settings");
        sf.deleteFile();
        juce::PropertiesFile::Options o;
        o.applicationName = "A-Series";
        o.filenameSuffix = "settings";
        o.folderName = "A-Series";
        o.osxLibrarySubFolder = "Application Support";
        juce::PropertiesFile pf(sf, o);
        pf.setValue("fw_folder", fw_dir.getFullPathName());
        pf.setValue("turbo_boot", false);
        pf.setValue("a5000", false);
        pf.setValue("simm", 0);
        pf.setValue(key, val);
        pf.saveIfNeeded();
    };

    // 1. Pre-m47 migration: image_folder / floppy_folder and browse_folder migrate when "library" is absent.
    write_legacy_settings("image_folder", lib_fallback.getFullPathName());
    {
        aseries::Processor p_img;
        check(p_img.settings().library == lib_fallback.getFullPathName(),
              "legacy image_folder migrates when library and browse_folder are absent");
    }
    write_legacy_settings("floppy_folder", lib_fallback.getFullPathName());
    {
        aseries::Processor p_flp;
        check(p_flp.settings().library == lib_fallback.getFullPathName(),
              "legacy floppy_folder migrates when library/browse_folder/image_folder are absent");
    }
    write_legacy_settings("browse_folder", lib_legacy.getFullPathName());

    aseries::Processor proc;
    check(wait_until([&] { return proc.running(); }), "library test instance boots cleanly");
    check(proc.settings().library == lib_legacy.getFullPathName(),
          "legacy browse_folder migrates when library key is absent");

    aseries::SettingsPanel panel(proc);
    aseries::PanelView front_panel(proc);
    front_panel.setBounds(0, 0, 900, 185);
    front_panel.sync_from_processor();
    auto paint_panel = [&] {
        juce::Image img(juce::Image::ARGB, 900, 185, true);
        juce::Graphics g(img);
        front_panel.paint(g);
    };
    paint_panel();

    auto* lib_path = dynamic_cast<juce::Label*>(find_id(panel, "library_folder_path"));
    auto* lib_clear = dynamic_cast<juce::TextButton*>(find_id(panel, "library_folder_clear"));
    auto* scsi_path = dynamic_cast<juce::Label*>(find_id(panel, "scsi_folder_path"));
    check(lib_path && lib_clear && scsi_path, "library folder Settings controls exist");
    if (!lib_path || !lib_clear || !scsi_path) return;
    check(bool(lib_clear->onClick), "library folder Clear button has synchronous onClick handler");

    check(lib_path->getText() == lib_legacy.getFullPathName(),
          "SettingsPanel initially displays migrated library folder");
    check(front_panel.browser_path() == "/lib_legacy" && front_panel.browser_selected_label() == "same.wav",
          "PanelView initially shows migrated library folder at row 0");

    // Prepare live audio stream across 48 kHz and 192 kHz to verify zero restarts or non-finite output.
    auto check_live_audio = [&](double rate, int bs, const char* tag) {
        proc.prepareToPlay(rate, bs);
        juce::AudioBuffer<float> buf(2, bs);
        juce::MidiBuffer midi;
        bool ok = true;
        for (int b = 0; b < 4; ++b) {
            buf.clear();
            midi.clear();
            proc.processBlock(buf, midi);
            if (buf.hasBeenCleared()) ok = false;
            for (int c = 0; c < 2; ++c)
                for (int i = 0; i < bs; ++i)
                    if (!std::isfinite(buf.getSample(c, i))) ok = false;
        }
        check(ok, std::string("live processBlock stays finite and active during ") + tag);
    };
    check_live_audio(48000.0, 256, "initial library state (48 kHz)");

    // Guard check: empty path for row 0 (Firmware folder) must be a no-op.
    const uint64_t gen_before = proc.engine_gen();
    panel.apply_folder_choice(0, {});
    check(proc.settings().fw_folder == fw_dir.getFullPathName() && proc.engine_gen() == gen_before,
          "apply_folder_choice(0, empty) is a safe no-op");

    // Stage an unapplied SCSI folder edit to ensure Library folder saves do not commit it or restart.
    panel.apply_folder_choice(2, scsi_staged.getFullPathName());
    check(proc.settings().scsi_folder.isEmpty() && scsi_path->getText() == scsi_staged.getFullPathName(),
          "SCSI folder choice stays staged until Apply folders and restart");

    // 2. Changing Library folder in Settings persists immediately (no restart, survives reopen & reload, syncs PanelView).
    panel.apply_folder_choice(1, lib_new.getFullPathName());
    check_live_audio(48000.0, 256, "Library folder change (48 kHz)");
    check(proc.settings().library == lib_new.getFullPathName(),
          "changing Library folder saves immediately to Processor settings");
    check(lib_path->getText() == lib_new.getFullPathName(),
          "Library folder label updates immediately");
    check(proc.engine_gen() == gen_before,
          "changing Library folder does not restart the sampler");
    check(proc.settings().scsi_folder.isEmpty() && scsi_path->getText() == scsi_staged.getFullPathName(),
          "changing Library folder preserves unapplied SCSI folder edit");

    // Paint PanelView even before sync_from_processor() runs (exercises fold_path() const guard), then sync and check row 0.
    check(front_panel.browser_path() == "/lib_new",
          "PanelView fold_path() stays valid before timer sync after Library change");
    paint_panel();
    front_panel.sync_from_processor();
    paint_panel();
    check(front_panel.browser_path() == "/lib_new" && front_panel.browser_selected_label() == "a_first.wav",
          "PanelView resets to row 0 of new Library folder without jumping to colliding item name");

    // Simulate closing and reopening Settings (Editor::settings_show calls panel.load()).
    panel.load();
    check(lib_path->getText() == lib_new.getFullPathName(),
          "changed Library folder survives closing and reopening Settings");

    // Simulate a fresh plug-in instance reading A-Series.settings from disk.
    {
        aseries::Processor fresh;
        check(fresh.settings().library == lib_new.getFullPathName(),
              "changed Library folder persists to A-Series.settings for new instances");
    }

    // 3. Clearing Library folder persists immediately and must NOT resurrect legacy browse_folder.
    panel.apply_folder_choice(2, scsi_staged.getFullPathName());
    lib_clear->onClick();
    check_live_audio(192000.0, 64, "Library folder clear (192 kHz)");
    check(proc.settings().library.isEmpty(),
          "clearing Library folder saves empty path immediately to Processor settings");
    check(lib_path->getText().startsWith("("),
          "cleared Library folder shows placeholder hint");
    check(proc.engine_gen() == gen_before,
          "clearing Library folder does not restart the sampler");
    check(proc.settings().scsi_folder.isEmpty() && scsi_path->getText() == scsi_staged.getFullPathName(),
          "clearing Library folder preserves unapplied SCSI folder edit");

    paint_panel();
    front_panel.sync_from_processor();
    paint_panel();
    check(front_panel.browser_path().isEmpty()
          && front_panel.browser_item_count() == 1
          && front_panel.browser_selected_label() == "+ Choose the library folder...",
          "PanelView switches to choose-library prompt when Library folder is cleared");

    panel.load();
    check(lib_path->getText().startsWith("("),
          "cleared Library folder stays empty after closing and reopening Settings");

    {
        aseries::Processor fresh_cleared;
        check(fresh_cleared.settings().library.isEmpty(),
              "cleared Library folder stays empty across reload (does not resurrect legacy browse_folder)");
    }

    // 4. External update (e.g. front-panel "+ Library folder...") syncs open SettingsPanel and is not clobbered by edited().
    panel.apply_folder_choice(2, scsi_staged.getFullPathName());
    {
        aseries::Settings ext = proc.settings();
        ext.library = lib_ext.getFullPathName();
        proc.set_settings(ext, false);
    }
    panel.sync_from_processor();
    front_panel.sync_from_processor();
    paint_panel();
    check(lib_path->getText() == lib_ext.getFullPathName(),
          "external Library folder update syncs open SettingsPanel");
    check(scsi_path->getText() == scsi_staged.getFullPathName(),
          "external Library folder sync preserves unapplied SCSI folder edit");
    check(front_panel.browser_path() == "/lib_ext" && front_panel.browser_selected_label() == "ext_only.wav",
          "PanelView syncs to externally updated Library folder");

    // 5. edited() (via row 0 firmware apply) must NOT overwrite a fresher external Library folder before timer sync.
    {
        aseries::Settings ext2 = proc.settings();
        ext2.library = lib_new.getFullPathName();
        proc.set_settings(ext2, false);
        // Deliberately do NOT call panel.sync_from_processor() yet (paths[1] still holds lib_ext).
        const juce::File fw_dir_alt = work_dir.getChildFile("fw_alt");
        write_synthetic_firmware(fw_dir_alt);
        panel.apply_folder_choice(0, fw_dir_alt.getFullPathName());
        check(wait_until([&] { return proc.running(); }), "reboot after firmware folder change completes");
        check(proc.settings().library == lib_new.getFullPathName(),
              "edited() preserves fresher external Library folder update");
    }

    proc.releaseResources();
}

void test_optional_live_firmware(const juce::File& real_fw_dir)
{
    aseries::Processor a;
    aseries::Settings s = a.settings();
    s.fw_folder = real_fw_dir.getFullPathName();
    s.turbo_boot = true;
    s.a5000 = true;
    s.simm = 32;
    a.set_settings(s, true);
    check(wait_until([&] { return a.running(); }, 25000), "[live-fw] A5000 V1.50 boots cleanly");
    if (!a.running()) return;

    // Activate ed_mode briefly and verify save_state strips temporary ed_mode patches cleanly
    a.ed_mode(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    juce::MemoryBlock snap;
    a.getStateInformation(snap);
    a.ed_mode(false);

    aseries::PanelOut out_a;
    a.pull(out_a, 0);

    // Restore into a fresh processor with mismatched global defaults (A4000 / 0 MB)
    aseries::Processor b;
    aseries::Settings sb = b.settings();
    sb.fw_folder = real_fw_dir.getFullPathName();
    sb.turbo_boot = true;
    sb.a5000 = false;
    sb.simm = 0;
    b.set_settings(sb, false);
    const auto t0 = std::chrono::steady_clock::now();
    b.setStateInformation(snap.getData(), int(snap.getSize()));
    check(wait_until([&] { return b.running(); }, 10000), "[live-fw] snapshot restores into fresh processor");
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    check(b.is_a5000() && b.active_simm() == 32, "[live-fw] restored hardware matches A5000 / 32 MB SIMM");
    check(ms < 5000, "[live-fw] restore skipped cold boot (" + std::to_string(ms) + " ms)");
    aseries::PanelOut out_b;
    b.pull(out_b, 0);
    check(out_b.lcd == out_a.lcd, "[live-fw] restored LCD matches saved LCD");
    b.prepareToPlay(48000.0, 256);
    juce::AudioBuffer<float> live_buf(2, 256);
    live_buf.clear();
    juce::MidiBuffer live_midi;
    b.processBlock(live_buf, live_midi);
    bool live_finite = true;
    for (int c = 0; c < 2; ++c)
        for (int i = 0; i < 256; ++i)
            if (!std::isfinite(live_buf.getSample(c, i))) live_finite = false;
    check(live_finite, "[live-fw] restored A5000 renders finite audio");
}

}  // namespace

int main()
{
    const juce::File root = juce::File::getSpecialLocation(juce::File::tempDirectory)
        .getChildFile("aseries_plugin_state_test_" + juce::String(juce::Random::getSystemRandom().nextInt64()));
    const juce::File settings_dir = root.getChildFile("settings");
    const juce::File fw_dir = root.getChildFile("fw");
    const juce::File work_dir = root.getChildFile("work");
    settings_dir.createDirectory();
    work_dir.createDirectory();
    write_synthetic_firmware(fw_dir);

    const juce::String prev_settings = juce::SystemStats::getEnvironmentVariable("ASERIES_SETTINGS_DIR", {});
    set_env("ASERIES_SETTINGS_DIR", settings_dir.getFullPathName().toRawUTF8());

    {
        juce::ScopedJuceInitialiser_GUI juceInit;
        test_inline_disk_and_duplicate_track(fw_dir, work_dir);
        test_missing_dir_corrupt_and_need_firmware(fw_dir, work_dir);
        test_settings_panel_isolation_and_layout(fw_dir);
        test_library_folder_settings(fw_dir, work_dir);
        if (const char* live_fw = std::getenv("ASERIES_TEST_FW_DIR"); live_fw && *live_fw) {
            const juce::File d(juce::String::fromUTF8(live_fw));
            if (d.isDirectory()) test_optional_live_firmware(d);
        }
    }

    set_env("ASERIES_SETTINGS_DIR", prev_settings.isNotEmpty() ? prev_settings.toRawUTF8() : nullptr);
    root.deleteRecursively();

    if (g_fails) {
        std::fprintf(stderr, "plugin_state_test: %d FAILED\n", g_fails);
        return 1;
    }
    std::printf("plugin_state_test: ok\n");
    return 0;
}
