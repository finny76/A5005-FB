#pragma once
#include "PluginProcessor.h"
#include <juce_gui_basics/juce_gui_basics.h>

namespace aseries {
// First-stage snapshot browser. Uses the upstream DAW-state path, not a real-time state swap.
class FastBrowse : public juce::Component, private juce::Timer {
public:
    explicit FastBrowse(Processor& p) : proc(p) {
        for (auto* b : {&prev, &next, &up, &down, &save, &refresh, &folder, &star, &mark}) addAndMakeVisible(*b);
        for (auto* l : {&heading, &current, &status}) addAndMakeVisible(*l);
        heading.setText("A5005 FASTBROWSE  /  SNAPSHOT PROTOTYPE", juce::dontSendNotification);
        heading.setColour(juce::Label::textColourId, juce::Colour(0xffc4d37c));
        current.setColour(juce::Label::textColourId, juce::Colour(0xffd7e49a));
        current.setFont(juce::Font(19.0f, juce::Font::bold));
        addAndMakeVisible(search); addAndMakeVisible(bank); addAndMakeVisible(patch);
        search.setTextToShowWhenEmpty("Search saved patches", juce::Colours::grey);
        search.onTextChange = [this]{ rebuild(); };
        bank.onChange = [this]{ rebuildPatches(); if (!visible.isempty()) load(0); };
        patch.onChange = [this]{ if (patch.getSelectedId() > 0) load(patch.getSelectedId()-1); };
        prev.onClick = [this]{ step(-1); }; next.onClick = [this]{ step(1); };
        up.onClick = [this]{ bankStep(-1); }; down.onClick = [this]{ bankStep(1); };
        refresh.onClick = [this]{ scan(); };
        folder.onClick = [this]{ root.createDirectory(); root.startAsProcess(); };
        mark.onClick = [this]{ if(!selected.existsAsFile()) return; auto f=selected.getSiblingFile(selected.getFileName()+".favorite"); if(f.existsAsFile()) f.deleteFile(); else f.replaceWithText("favorite"); rebuild(); };
        star.onClick = [this]{ favoritesOnly = !favoritesOnly; star.setButtonText(favoritesOnly ? "All patches" : "Favorites"); rebuild(); };
        save.onClick = [this]{ capture(); };
        root = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("A5005-FastBrowse").getChildFile("Presets");
        scan(); startTimerHz(5);
    }
    void paint(juce::Graphics& g) override { g.fillAll(juce::Colour(0xff26292c)); }
    void resized() override {
        auto r=getLocalBounds().reduced(10,5); auto top=r.removeFromTop(26);
        heading.setBounds(top.removeFromLeft(top.getWidth()/2)); status.setBounds(top);
        auto row=r.removeFromTop(32); up.setBounds(row.removeFromLeft(42).reduced(2)); down.setBounds(row.removeFromLeft(42).reduced(2));
        bank.setBounds(row.removeFromLeft(row.getWidth()/3).reduced(2)); prev.setBounds(row.removeFromLeft(42).reduced(2));
        next.setBounds(row.removeFromRight(42).reduced(2)); patch.setBounds(row.reduced(2));
        auto bottom=r.removeFromTop(30); save.setBounds(bottom.removeFromRight(140).reduced(2)); refresh.setBounds(bottom.removeFromRight(75).reduced(2));
        folder.setBounds(bottom.removeFromRight(100).reduced(2)); star.setBounds(bottom.removeFromRight(100).reduced(2)); mark.setBounds(bottom.removeFromRight(90).reduced(2)); search.setBounds(bottom.reduced(2));
        current.setBounds(r);
    }
private:
    Processor& proc; juce::File root; juce::Array<juce::File> files, visible;
    juce::StringArray banks; juce::File selected; bool favoritesOnly=false, busy=false;
    juce::Label heading,current,status; juce::TextEditor search; juce::ComboBox bank,patch;
    juce::TextButton prev{"<"},next{">"},up{juce::String::fromUTF8("\xe2\x86\x91")},down{juce::String::fromUTF8("\xe2\x86\x93")},save{"Save current patch"},refresh{"Rescan"},folder{"Open folder"},star{"Favorites"},mark{"Toggle star"};
    void say(const juce::String& s){ status.setText(s,juce::dontSendNotification); }
    bool match(const juce::File& f) const { return f.getFileNameWithoutExtension().containsIgnoreCase(search.getText()) && (!favoritesOnly || f.getSiblingFile(f.getFileName()+".favorite").existsAsFile()); }
    void scan(){ files.clear(); root.findChildFiles(files,juce::File::findFiles,true,"*.fbpreset"); rebuild(); say(juce::String(files.size())+" saved snapshots"); }
    void rebuild(){ auto old=bank.getText(); banks.clear(); for(auto& f:files) if(match(f)) banks.addIfNotAlreadyThere(f.getParentDirectory().getRelativePathFrom(root)); banks.sort(true); bank.clear(juce::dontSendNotification); bank.addItemList(banks,1); int i=banks.indexOf(old); if(banks.size()) bank.setSelectedId(i>=0?i+1:1,juce::dontSendNotification); rebuildPatches(); }
    void rebuildPatches(){ visible.clear(); patch.clear(juce::dontSendNotification); for(auto& f:files) if(match(f)&&f.getParentDirectory().getRelativePathFrom(root)==bank.getText()) visible.add(f); struct Compare { int compareElements(const juce::File& a,const juce::File& b) const { return a.getFileName().compareNatural(b.getFileName()); } } cmp; visible.sort(cmp); for(int i=0;i<visible.size();++i) patch.addItem(visible[i].getFileNameWithoutExtension(),i+1); int i=visible.indexOf(selected); if(i>=0) patch.setSelectedId(i+1,juce::dontSendNotification); }
    void step(int d){ if(busy||visible.isEmpty()) return; int i=patch.getSelectedId()-1; load(i<0?(d>0?0:visible.size()-1):(i+d+visible.size())%visible.size()); }
    void bankStep(int d){ if(busy||banks.isEmpty()) return; bank.setSelectedId((bank.getSelectedId()-1+d+banks.size())%banks.size()+1,juce::dontSendNotification); rebuildPatches(); if(!visible.isEmpty()) load(0); }
    void load(int i){ if(busy||i<0||i>=visible.size()) return; auto f=visible[i]; juce::MemoryBlock data; if(f.getSize()<=0||f.getSize()>268435456||!f.loadFileAsData(data)){say("Cannot read snapshot");return;} auto t=juce::ValueTree::readFromData(data.getData(),data.getSize()); if(!t.hasType("ASeries")||t.getProperty("state_mode").toString()!="inline"||!t.getProperty("state_blob").getBinaryData()){say("Invalid snapshot");return;} for(auto key : {"cd", "drive", "floppy"}) { auto path=t.getProperty(key).toString(); if(path.isNotEmpty() && !juce::File(path).existsAsFile()){say("Missing original media: "+path);return;} } busy=true; say("Restoring snapshot..."); selected=f; patch.setSelectedId(i+1,juce::dontSendNotification); current.setText(f.getFileNameWithoutExtension(),juce::dontSendNotification); proc.setStateInformation(data.getData(),int(data.getSize())); }
    void capture(){ if(busy||proc.status()!=Processor::Status::Running||proc.loading()){say("Wait for sampler to finish loading");return;} if(proc.state_threshold_mb()!=kStateThresholdNever){say("Set Save state to disk: Never first");return;} auto dir=root.getChildFile("Captured"); if(!dir.createDirectory()){say("Cannot create preset folder");return;} auto f=dir.getNonexistentChildFile("Patch-"+juce::Time::getCurrentTime().formatted("%Y%m%d-%H%M%S"),".fbpreset",false); juce::MemoryBlock data; proc.getStateInformation(data); auto t=juce::ValueTree::readFromData(data.getData(),data.getSize()); if(t.getProperty("state_mode").toString()!="inline"||!t.getProperty("state_blob").getBinaryData()||!f.replaceWithData(data.getData(),data.getSize())){say("Snapshot capture failed");return;} selected=f; scan(); current.setText(f.getFileNameWithoutExtension(),juce::dontSendNotification); say("Saved; rename or move file to organize banks"); }
    void timerCallback() override { if(busy && proc.status()!=Processor::Status::Booting){busy=false; say(proc.status()==Processor::Status::Running?"Restored (check playback)":"Restore failed");} for(auto* b:{&prev,&next,&up,&down,&save}) b->setEnabled(!busy); bank.setEnabled(!busy); patch.setEnabled(!busy); }
};
}
