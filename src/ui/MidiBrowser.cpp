#include "MidiBrowser.h"

#include "Config.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <map>

namespace glorp
{

namespace
{
bool isMidiFile(const juce::File &file)
{
    const auto ext = file.getFileExtension().toLowerCase();
    return ext == ".mid" || ext == ".midi";
}

juce::String displayNameForFile(const juce::File &file)
{
    return file.getFileNameWithoutExtension();
}

double fileBpm(const juce::MidiFile &midi)
{
    for (int track = 0; track < midi.getNumTracks(); ++track)
    {
        if (const auto *sequence = midi.getTrack(track))
        {
            for (int event = 0; event < sequence->getNumEvents(); ++event)
            {
                const auto &message = sequence->getEventPointer(event)->message;

                if (message.isTempoMetaEvent())
                {
                    const auto secondsPerQuarter = message.getTempoSecondsPerQuarterNote();

                    if (secondsPerQuarter > 0.0)
                        return 60.0 / secondsPerQuarter;
                }
            }
        }
    }

    return 120.0;
}

juce::String sanitise(const juce::String &text)
{
    return text.retainCharacters("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_")
        .trim();
}

template <typename Char>
bool isDigitChar(Char character)
{
    return character >= static_cast<Char>('0') && character <= static_cast<Char>('9');
}

bool extractBpmFromText(const juce::String &text, double &bpmOut)
{
    const auto lower = text.toLowerCase();
    const int length = lower.length();

    for (int i = 0; i + 3 <= length; ++i)
    {
        if (lower[i] != 'b' || lower[i + 1] != 'p' || lower[i + 2] != 'm')
            continue;

        // Prefer tokens such as "147 BPM", "147bpm" and "119bpmSeattle".
        int cursor = i - 1;
        while (cursor >= 0 && (lower[cursor] == ' ' || lower[cursor] == '\t'))
            --cursor;

        if (cursor >= 0 && (lower[cursor] == '-' || lower[cursor] == '_'))
            --cursor;

        const int digitsEnd = cursor;
        while (cursor >= 0 && isDigitChar(lower[cursor]))
            --cursor;
        const int digitsStart = cursor + 1;

        if (digitsEnd >= digitsStart)
        {
            int before = digitsStart - 1;
            while (before >= 0 && (lower[before] == ' ' || lower[before] == '\t'))
                --before;

            bool isRange = false;
            if (before >= 0 && (lower[before] == '-' || lower[before] == '_'))
            {
                int beforeSeparator = before - 1;
                while (beforeSeparator >= 0
                       && (lower[beforeSeparator] == ' ' || lower[beforeSeparator] == '\t'))
                    --beforeSeparator;

                if (beforeSeparator >= 0 && isDigitChar(lower[beforeSeparator]))
                    isRange = true;
            }

            if (!isRange)
            {
                const int value = lower.substring(digitsStart, digitsEnd + 1).getIntValue();

                if (value >= 20 && value <= 400)
                {
                    bpmOut = static_cast<double>(value);
                    return true;
                }
            }
        }

        // Also accept "BPM 147" / "BPM-147".
        cursor = i + 3;
        while (cursor < length && (lower[cursor] == ' ' || lower[cursor] == '\t'))
            ++cursor;
        if (cursor < length
            && (lower[cursor] == '-' || lower[cursor] == '_' || lower[cursor] == ':'))
            ++cursor;

        if (cursor < length && isDigitChar(lower[cursor]))
        {
            const int start = cursor;
            while (cursor < length && isDigitChar(lower[cursor]))
                ++cursor;

            int after = cursor;
            while (after < length && (lower[after] == ' ' || lower[after] == '\t'))
                ++after;

            const bool isRange = after < length && lower[after] == '-'
                                 && after + 1 < length && isDigitChar(lower[after + 1]);

            if (!isRange)
            {
                const int value = lower.substring(start, cursor).getIntValue();

                if (value >= 20 && value <= 400)
                {
                    bpmOut = static_cast<double>(value);
                    return true;
                }
            }
        }
    }

    return false;
}

bool extractTimeSignatureFromText(const juce::String &text, int &numeratorOut, int &denominatorOut)
{
    const int length = text.length();

    for (int i = 0; i < length; ++i)
    {
        if (!isDigitChar(text[i]))
            continue;

        if (i > 0 && isDigitChar(text[i - 1]))
            continue;

        int cursor = i;
        while (cursor < length && isDigitChar(text[cursor]) && cursor - i < 2)
            ++cursor;

        if (cursor >= length || isDigitChar(text[cursor]))
            continue;

        const auto separator = text[cursor];

        if (separator != '-' && separator != '_' && separator != '/')
            continue;

        const int denominatorStart = cursor + 1;
        int denominatorCursor = denominatorStart;

        while (denominatorCursor < length && isDigitChar(text[denominatorCursor])
               && denominatorCursor - denominatorStart < 2)
            ++denominatorCursor;

        if (denominatorCursor == denominatorStart)
            continue;

        if (denominatorCursor < length && isDigitChar(text[denominatorCursor]))
            continue;

        const int numerator = text.substring(i, cursor).getIntValue();
        const int denominator =
            text.substring(denominatorStart, denominatorCursor).getIntValue();

        const bool validDenominator = denominator == 2 || denominator == 4 || denominator == 8
                                      || denominator == 16 || denominator == 32;

        if (numerator >= 2 && numerator <= 16 && validDenominator)
        {
            numeratorOut = numerator;
            denominatorOut = denominator;
            return true;
        }
    }

    return false;
}

void extractPathMetadata(const juce::File &file,
                         const juce::File &libraryRoot,
                         bool &hasBpm,
                         double &bpm,
                         bool &hasTimeSignature,
                         int &timeSigNumerator,
                         int &timeSigDenominator)
{
    juce::String relativePath =
        libraryRoot != juce::File() ? file.getRelativePathFrom(libraryRoot) : file.getFileName();

    if (relativePath.isEmpty() || relativePath.startsWith(".."))
        relativePath = file.getFileName();

    juce::StringArray segments;
    segments.addTokens(relativePath, "/\\", "");

    if (segments.isEmpty())
        segments.add(file.getFileName());

    // Walk from the loop file outwards. A loop filename label wins over
    // parent folder labels, and the nearest folder wins over pack-level ones.
    for (int index = segments.size() - 1; index >= 0; --index)
    {
        auto segment = segments[index];

        if (index == segments.size() - 1)
            segment = juce::File(segment).getFileNameWithoutExtension();

        if (segment.isEmpty())
            continue;

        if (!hasBpm && extractBpmFromText(segment, bpm))
            hasBpm = true;

        if (!hasTimeSignature
            && extractTimeSignatureFromText(segment, timeSigNumerator, timeSigDenominator))
            hasTimeSignature = true;

        if (hasBpm && hasTimeSignature)
            break;
    }
}
} // namespace

//==============================================================================
class MidiBrowser::Column : public juce::Component, private juce::ListBoxModel
{
  public:
    Column(MidiBrowser &ownerIn, juce::String titleIn) : owner(ownerIn), title(std::move(titleIn))
    {
        list.setModel(this);
        list.setRowHeight(25);
        list.setMultipleSelectionEnabled(false);
        list.setOutlineThickness(0);
        list.setColour(juce::ListBox::backgroundColourId, owner.theme.trough);
        list.setColour(juce::ListBox::outlineColourId, juce::Colours::transparentBlack);
        addAndMakeVisible(list);
    }

    void setTheme(const Theme &t)
    {
        theme = t;
        list.setColour(juce::ListBox::backgroundColourId, theme.trough);
        repaint();
    }

    void setItems(juce::StringArray newItems, bool autoSelect = true)
    {
        items = std::move(newItems);
        suppressCallback = true;
        list.updateContent();
        if (items.isEmpty() || !autoSelect)
            list.deselectAllRows();
        else
            list.selectRow(0);
        suppressCallback = false;
        repaint();

        if (autoSelect && onSelectionChanged)
            onSelectionChanged(items.isEmpty() ? -1 : 0);
    }

    void clearSelection()
    {
        list.deselectAllRows();
    }

    int getSelectedRow() const { return list.getSelectedRow(); }

    void selectRow(int row)
    {
        if (row < 0 || row >= items.size())
            return;

        suppressCallback = true;
        list.selectRow(row);
        suppressCallback = false;

        if (onSelectionChanged)
            onSelectionChanged(row);
    }

    void selectRowSilent(int row)
    {
        suppressCallback = true;
        if (row >= 0 && row < items.size())
            list.selectRow(row);
        else
            list.deselectAllRows();
        suppressCallback = false;
    }

    int getNumRows() override { return items.size(); }

    void paintListBoxItem(int row, juce::Graphics &g, int width, int height, bool rowIsSelected) override
    {
        if (row < 0 || row >= items.size())
            return;

        if (rowIsSelected)
        {
            g.setColour(theme.accent.withAlpha(0.20f));
            g.fillRoundedRectangle(2.0f, 1.0f, static_cast<float>(width) - 4.0f, static_cast<float>(height) - 2.0f, 4.0f);
            g.setColour(theme.accent);
            g.drawRoundedRectangle(2.5f, 1.5f, static_cast<float>(width) - 5.0f, static_cast<float>(height) - 3.0f, 4.0f, 1.0f);
        }

        const bool hasExtra = static_cast<bool>(rowExtraPainter);
        const int extraWidth = hasExtra ? 72 : 0;

        g.setColour(rowIsSelected ? theme.ink : theme.inkSoft);
        g.setFont(uiFont(11.0f));
        g.drawFittedText(items[row],
                         juce::Rectangle<int>(10, 0, width - 20 - extraWidth, height),
                         juce::Justification::centredLeft,
                         1,
                         0.82f);

        if (hasExtra)
            rowExtraPainter(row, g, juce::Rectangle<int>(width - extraWidth - 8, 4, extraWidth, std::max(6, height - 8)), rowIsSelected);
    }

    void selectedRowsChanged(int row) override
    {
        if (!suppressCallback && onSelectionChanged)
            onSelectionChanged(row);
    }

    void listBoxItemDoubleClicked(int row, const juce::MouseEvent &) override
    {
        if (row >= 0 && onDoubleClick)
            onDoubleClick(row);
    }

    void paint(juce::Graphics &g) override
    {
        auto b = getLocalBounds().toFloat();
        g.setColour(theme.panel);
        g.fillRoundedRectangle(b, 6.0f);
        g.setColour(theme.panelEdge);
        g.drawRoundedRectangle(b.reduced(0.5f), 6.0f, 1.0f);

        g.setColour(theme.inkSoft);
        g.setFont(displayFont(11.0f));
        g.drawText(title, juce::Rectangle<int>(10, 4, getWidth() - 20, 18), juce::Justification::centredLeft, false);

        g.setColour(theme.accent);
        g.setFont(uiFont(9.0f).boldened());
        g.drawText(juce::String(items.size()), juce::Rectangle<int>(getWidth() - 42, 4, 30, 18),
                   juce::Justification::centredRight, false);

        g.setColour(theme.panelEdge);
        g.drawHorizontalLine(24, 6.0f, static_cast<float>(getWidth() - 6));
    }

    void resized() override { list.setBounds(6, 28, getWidth() - 12, getHeight() - 36); }

    std::function<void(int)> onSelectionChanged;
    std::function<void(int)> onDoubleClick;
    std::function<void(int, juce::Graphics &, juce::Rectangle<int>, bool)> rowExtraPainter;

  private:
    MidiBrowser &owner;
    Theme theme = Theme::suite();
    juce::String title;
    juce::StringArray items;
    juce::ListBox list;
    bool suppressCallback = false;
};

//==============================================================================
MidiBrowser::MidiBrowser(PluginProcessor &processorIn) : processor(processorIn)
{
    setOpaque(true);

    packColumn = std::make_unique<Column>(*this, "PACK");
    songColumn = std::make_unique<Column>(*this, "SONG");
    loopColumn = std::make_unique<Column>(*this, "LOOP");
    addAndMakeVisible(*packColumn);
    addAndMakeVisible(*songColumn);
    addAndMakeVisible(*loopColumn);

    packColumn->onSelectionChanged = [this](int row) { selectPack(row); };
    songColumn->onSelectionChanged = [this](int row) { selectSong(row); };
    loopColumn->onSelectionChanged = [this](int row) { selectLoop(row); };
    loopColumn->onDoubleClick = [this](int row)
    {
        selectLoop(row);
        auditionSelected();
    };
    loopColumn->rowExtraPainter = [this](int row, juce::Graphics &g, juce::Rectangle<int> area, bool rowSelected)
    {
        paintLoopPreview(row, g, area, rowSelected);
    };

    addAndMakeVisible(chooseButton);
    addAndMakeVisible(rescanButton);
    addAndMakeVisible(closeButton);
    addAndMakeVisible(sourceBox);
    addAndMakeVisible(speedBox);
    addAndMakeVisible(minBpmEditor);
    addAndMakeVisible(maxBpmEditor);
    addAndMakeVisible(timeSigBox);
    addAndMakeVisible(resetFiltersButton);
    addAndMakeVisible(playButton);
    addAndMakeVisible(pauseButton);
    addAndMakeVisible(stopButton);
    addAndMakeVisible(loopButton);
    addAndMakeVisible(exportButton);

    chooseButton.onClick = [this] { chooseLibrary(); };
    rescanButton.onClick = [this] { refreshLibrary(true, true); };
    closeButton.onClick = [this]
    {
        // Leaving the loop browser does not stop the audition; the Stop button
        // (or leaving to MIDI view) is the explicit transport control.
        if (onCloseRequested)
            onCloseRequested();
    };
    playButton.onClick = [this] { auditionSelected(); };
    pauseButton.onClick = [this]
    {
        if (auditionPaused)
            resumeAudition();
        else
            pauseAudition();
    };
    stopButton.onClick = [this] { stopAudition(); };
    loopButton.setClickingTogglesState(true);
    loopButton.onClick = [this] { updateTransportButtons(); };
    sourceBox.onChange = [this]
    {
        processor.getSettings().midiSourceProfile = sourceBox.getText();
        processor.getSettings().markDirty();
        processor.getSettings().saveIfChanged();
        processor.rebuildMidiThruMap();
        setStatus("Source map: " + sourceBox.getText());
    };

    speedBox.addItem("0.5x", 1);
    speedBox.addItem("1.0x", 2);
    speedBox.addItem("2.0x", 3);
    speedBox.setSelectedId(2, juce::dontSendNotification);
    speedBox.onChange = [this]
    {
        const auto text = speedBox.getText();
        playbackSpeed = text.startsWith("0.5") ? 0.5 : (text.startsWith("2") ? 2.0 : 1.0);
        processor.getSettings().midiPreviewSpeed = playbackSpeed;
        processor.getSettings().markDirty();
        processor.getSettings().saveIfChanged();
        setStatus("Speed: " + text);
    };
    for (auto *editor : {&minBpmEditor, &maxBpmEditor})
    {
        editor->setInputRestrictions(6, "0123456789.");
        editor->setJustification(juce::Justification::centredLeft);
        editor->onTextChange = [this] { applyFilters(); };
    }
    minBpmEditor.setTextToShowWhenEmpty("min", theme.inkSoft);
    maxBpmEditor.setTextToShowWhenEmpty("max", theme.inkSoft);

    timeSigBox.addItem("ANY", 1);
    timeSigBox.addItem("4/4", 2);
    timeSigBox.addItem("3/4", 3);
    timeSigBox.addItem("2/4", 4);
    timeSigBox.addItem("6/8", 5);
    timeSigBox.addItem("12/8", 6);
    timeSigBox.addItem("5/4", 7);
    timeSigBox.addItem("7/8", 8);
    timeSigBox.setSelectedId(1, juce::dontSendNotification);
    timeSigBox.onChange = [this] { applyFilters(); };
    resetFiltersButton.onClick = [this] { resetFilters(); };

    exportButton.onClick = [this] { setStatus("Drag the DRAG MIDI button into your DAW."); };
    exportButton.onDragStart = [this](juce::Component *source) { startExportDrag(source); };

    updateTransportButtons();

    setTheme(theme);
    refreshLibrary();
}

MidiBrowser::~MidiBrowser()
{
    stopAudition();
}

void MidiBrowser::setTheme(const Theme &newTheme)
{
    theme = newTheme;
    packColumn->setTheme(theme);
    songColumn->setTheme(theme);
    loopColumn->setTheme(theme);

    for (auto *button : {&chooseButton,
                         &rescanButton,
                         &closeButton,
                         &resetFiltersButton,
                         &playButton,
                         &pauseButton,
                         &stopButton,
                         &loopButton,
                         static_cast<juce::TextButton *>(&exportButton)})
    {
        button->setColour(juce::TextButton::textColourOffId, theme.ink);
        button->setColour(juce::TextButton::textColourOnId, theme.background);
        button->setColour(juce::TextButton::buttonColourId, theme.panel);
        button->setColour(juce::TextButton::buttonOnColourId, theme.accent);
    }

    sourceBox.setColour(juce::ComboBox::backgroundColourId, theme.panel);
    sourceBox.setColour(juce::ComboBox::textColourId, theme.ink);
    sourceBox.setColour(juce::ComboBox::outlineColourId, theme.panelEdge);
    sourceBox.setColour(juce::ComboBox::arrowColourId, theme.accent);
    sourceBox.setColour(juce::ComboBox::focusedOutlineColourId, theme.accent);

    speedBox.setColour(juce::ComboBox::backgroundColourId, theme.panel);
    speedBox.setColour(juce::ComboBox::textColourId, theme.ink);
    speedBox.setColour(juce::ComboBox::outlineColourId, theme.panelEdge);
    speedBox.setColour(juce::ComboBox::arrowColourId, theme.accent);
    speedBox.setColour(juce::ComboBox::focusedOutlineColourId, theme.accent);

    timeSigBox.setColour(juce::ComboBox::backgroundColourId, theme.panel);
    timeSigBox.setColour(juce::ComboBox::textColourId, theme.ink);
    timeSigBox.setColour(juce::ComboBox::outlineColourId, theme.panelEdge);
    timeSigBox.setColour(juce::ComboBox::arrowColourId, theme.accent);
    timeSigBox.setColour(juce::ComboBox::focusedOutlineColourId, theme.accent);

    for (auto *editor : {&minBpmEditor, &maxBpmEditor})
    {
        editor->setFont(uiFont(11.0f));
        editor->setColour(juce::TextEditor::backgroundColourId, theme.panel);
        editor->setColour(juce::TextEditor::textColourId, theme.ink);
        editor->setColour(juce::TextEditor::outlineColourId, theme.panelEdge);
        editor->setColour(juce::TextEditor::focusedOutlineColourId, theme.accent);
        editor->setColour(juce::TextEditor::highlightColourId, theme.accent.withAlpha(0.35f));
        editor->setColour(juce::TextEditor::highlightedTextColourId, theme.background);
        editor->setColour(juce::TextEditor::shadowColourId, juce::Colours::transparentBlack);
    }
    minBpmEditor.setTextToShowWhenEmpty("min", theme.inkSoft);
    maxBpmEditor.setTextToShowWhenEmpty("max", theme.inkSoft);

    repaint();
}

juce::File MidiBrowser::libraryRoot() const
{
    const auto &settings = processor.getSettings();

    if (settings.midiLibraryPath.isNotEmpty())
        return juce::File(settings.midiLibraryPath);

    return settings.getConfigDirectory().getChildFile("midi_library");
}

void MidiBrowser::refreshLibrary(bool preserveSelection, bool stopPlayback)
{
    if (stopPlayback)
        stopAudition();

    const juce::String previousPack =
        selectedPack >= 0 && selectedPack < static_cast<int>(packs.size()) ? packs[static_cast<size_t>(selectedPack)].name : juce::String();
    const juce::String previousSong =
        selectedPack >= 0 && selectedPack < static_cast<int>(packs.size())
                && selectedSong >= 0 && selectedSong < static_cast<int>(packs[static_cast<size_t>(selectedPack)].songs.size())
            ? packs[static_cast<size_t>(selectedPack)].songs[static_cast<size_t>(selectedSong)].name
            : juce::String();
    const juce::String previousLoop = selectedLoopFile.getFileNameWithoutExtension();

    root = libraryRoot();
    root.createDirectory();

    sourceBox.clear(juce::dontSendNotification);

    int sourceId = 0;
    int selectedSourceId = 0;
    const auto &sourceName = processor.getSettings().midiSourceProfile;

    for (const auto &preset : MidiMap::availablePresets())
    {
        ++sourceId;
        sourceBox.addItem(preset.name, sourceId);

        if (preset.name.equalsIgnoreCase(sourceName))
            selectedSourceId = sourceId;
    }

    if (selectedSourceId == 0)
    {
        for (int i = 1; i <= sourceBox.getNumItems(); ++i)
        {
            if (sourceBox.getItemText(i - 1).equalsIgnoreCase("General MIDI (extended)"))
            {
                selectedSourceId = i;
                break;
            }
        }
    }

    if (selectedSourceId == 0 && sourceBox.getNumItems() > 0)
        selectedSourceId = 1;

    sourceBox.setSelectedId(selectedSourceId, juce::dontSendNotification);

    playbackSpeed = juce::jlimit(0.5, 2.0, processor.getSettings().midiPreviewSpeed);
    speedBox.setSelectedId(playbackSpeed < 0.75 ? 1 : (playbackSpeed > 1.5 ? 3 : 2), juce::dontSendNotification);

    packs.clear();
    selectedPack = -1;
    selectedSong = -1;
    selectedLoop = -1;
    selectedLoopFile = juce::File();

    auto scanLoops = [this](const juce::File &directory)
    {
        std::vector<juce::File> files;

        for (const auto &file : directory.findChildFiles(juce::File::findFiles, false, "*.mid"))
            if (isMidiFile(file))
                files.push_back(file);

        for (const auto &file : directory.findChildFiles(juce::File::findFiles, false, "*.midi"))
            if (isMidiFile(file))
                files.push_back(file);

        std::sort(files.begin(),
                  files.end(),
                  [](const juce::File &a, const juce::File &b)
                  { return a.getFileName().compareIgnoreCase(b.getFileName()) < 0; });

        std::vector<LoopEntry> entries;
        entries.reserve(files.size());

        for (const auto &file : files)
        {
            LoopEntry entry;
            entry.file = file;
            analyseLoop(entry);
            entries.push_back(std::move(entry));
        }

        return entries;
    };

    for (const auto &entry : juce::RangedDirectoryIterator(root, false, "*", juce::File::findDirectories))
    {
        PackEntry pack;
        pack.name = entry.getFile().getFileName();
        pack.directory = entry.getFile();

        for (const auto &songEntry :
             juce::RangedDirectoryIterator(pack.directory, false, "*", juce::File::findDirectories))
        {
            auto loops = scanLoops(songEntry.getFile());

            if (!loops.empty())
            {
                SongEntry song;
                song.name = songEntry.getFile().getFileName();
                song.directory = songEntry.getFile();
                song.loops = std::move(loops);
                pack.songs.push_back(std::move(song));
            }
        }

        auto looseLoops = scanLoops(pack.directory);

        if (!looseLoops.empty())
        {
            SongEntry song;
            song.name = "(root)";
            song.directory = pack.directory;
            song.loops = std::move(looseLoops);
            pack.songs.push_back(std::move(song));
        }

        if (!pack.songs.empty())
        {
            std::sort(pack.songs.begin(),
                      pack.songs.end(),
                      [](const SongEntry &a, const SongEntry &b)
                      { return a.name.compareIgnoreCase(b.name) < 0; });
            packs.push_back(std::move(pack));
        }
    }

    // A flat library with MIDI files directly in the root still works.
    auto rootLoops = scanLoops(root);
    if (!rootLoops.empty())
    {
        PackEntry pack;
        pack.name = root.getFileName().isNotEmpty() ? root.getFileName() : "Library";
        pack.directory = root;

        SongEntry song;
        song.name = "(root)";
        song.directory = root;
        song.loops = std::move(rootLoops);
        pack.songs.push_back(std::move(song));
        packs.push_back(std::move(pack));
    }

    std::sort(packs.begin(),
              packs.end(),
              [](const PackEntry &a, const PackEntry &b) { return a.name.compareIgnoreCase(b.name) < 0; });

    juce::StringArray packNames;
    for (const auto &pack : packs)
        packNames.add(pack.name);

    if (packs.empty())
    {
        packColumn->setItems({});
        songColumn->setItems({});
        loopColumn->setItems({});
    }
    else
    {
        packColumn->setItems(packNames);

        if (preserveSelection && previousPack.isNotEmpty())
        {
            for (int i = 0; i < static_cast<int>(packs.size()); ++i)
            {
                if (packs[static_cast<size_t>(i)].name == previousPack)
                {
                    packColumn->selectRow(i);
                    break;
                }
            }

            if (previousSong.isNotEmpty() && selectedPack >= 0
                && selectedPack < static_cast<int>(packs.size()))
            {
                const auto &songs = packs[static_cast<size_t>(selectedPack)].songs;

                for (int row = 0; row < static_cast<int>(displayedSongs.size()); ++row)
                {
                    const int songIndex = displayedSongs[static_cast<size_t>(row)];

                    if (songIndex >= 0 && songIndex < static_cast<int>(songs.size())
                        && songs[static_cast<size_t>(songIndex)].name == previousSong)
                    {
                        songColumn->selectRow(row);
                        break;
                    }
                }

                if (previousLoop.isNotEmpty() && selectedSong >= 0
                    && selectedSong < static_cast<int>(songs.size()))
                {
                    const auto &loops = songs[static_cast<size_t>(selectedSong)].loops;

                    for (int row = 0; row < static_cast<int>(displayedLoops.size()); ++row)
                    {
                        const int loopIndex = displayedLoops[static_cast<size_t>(row)];

                        if (loopIndex >= 0 && loopIndex < static_cast<int>(loops.size())
                            && loops[static_cast<size_t>(loopIndex)].file.getFileNameWithoutExtension() == previousLoop)
                        {
                            loopColumn->selectRow(row);
                            break;
                        }
                    }
                }
            }
        }
    }

    if (packs.empty())
        setStatus("No MIDI packs found in " + root.getFullPathName() + ". Use CHOOSE LIBRARY.", true);
    else
        setStatus("Library: " + root.getFullPathName());
}

void MidiBrowser::refreshIfNeeded()
{
    const auto desiredRoot = libraryRoot();

    if (packs.empty() || root != desiredRoot)
    {
        refreshLibrary(false, false);
        return;
    }

    repaint();
}

void MidiBrowser::chooseLibrary()
{
    auto chooser = std::make_shared<juce::FileChooser>("Choose MIDI library folder", root, "");
    auto safeThis = juce::Component::SafePointer<MidiBrowser>(this);

    chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                         [safeThis, chooser](const juce::FileChooser &fc)
                         {
                             if (safeThis == nullptr)
                                 return;

                             const auto result = fc.getResult();

                             if (result.isDirectory())
                             {
                                 safeThis->processor.getSettings().midiLibraryPath = result.getFullPathName();
                                 safeThis->processor.getSettings().markDirty();
                                 safeThis->processor.getSettings().saveIfChanged();
                                 safeThis->refreshLibrary(false, true);
                             }
                         });
}

void MidiBrowser::selectPack(int index)
{
    selectedPack = index;
    selectedSong = -1;
    selectedLoop = -1;
    selectedLoopFile = juce::File();
    stopAudition();

    populateSongs(-1);
}

void MidiBrowser::selectSong(int index)
{
    selectedSong = -1;
    selectedLoop = -1;
    selectedLoopFile = juce::File();
    stopAudition();

    if (index >= 0 && index < static_cast<int>(displayedSongs.size()))
        selectedSong = displayedSongs[static_cast<size_t>(index)];

    populateLoops(-1);
}

void MidiBrowser::populateSongs(int preferredFullSongIndex)
{
    juce::StringArray names;
    displayedSongs.clear();

    if (selectedPack >= 0 && selectedPack < static_cast<int>(packs.size()))
    {
        const auto &songs = packs[static_cast<size_t>(selectedPack)].songs;

        for (int i = 0; i < static_cast<int>(songs.size()); ++i)
        {
            if (!songHasVisibleLoops(songs[static_cast<size_t>(i)]))
                continue;

            displayedSongs.push_back(i);
            names.add(songs[static_cast<size_t>(i)].name);
        }
    }

    songColumn->setItems(names, false);

    int targetRow = -1;

    if (preferredFullSongIndex >= 0)
        for (int row = 0; row < static_cast<int>(displayedSongs.size()); ++row)
            if (displayedSongs[static_cast<size_t>(row)] == preferredFullSongIndex)
            {
                targetRow = row;
                break;
            }

    if (targetRow < 0 && !displayedSongs.empty())
        targetRow = 0;

    if (targetRow >= 0)
    {
        songColumn->selectRow(targetRow);
    }
    else
    {
        selectedSong = -1;
        selectedLoop = -1;
        selectedLoopFile = juce::File();
        displayedLoops.clear();
        loopColumn->setItems({}, false);
    }
}

void MidiBrowser::populateLoops(int preferredFullLoopIndex)
{
    juce::StringArray names;
    displayedLoops.clear();

    if (selectedPack >= 0 && selectedPack < static_cast<int>(packs.size()))
    {
        const auto &songs = packs[static_cast<size_t>(selectedPack)].songs;

        if (selectedSong >= 0 && selectedSong < static_cast<int>(songs.size()))
        {
            const auto &loops = songs[static_cast<size_t>(selectedSong)].loops;

            for (int i = 0; i < static_cast<int>(loops.size()); ++i)
            {
                if (!loopMatchesFilters(loops[static_cast<size_t>(i)]))
                    continue;

                displayedLoops.push_back(i);
                names.add(displayNameForFile(loops[static_cast<size_t>(i)].file));
            }
        }
    }

    loopColumn->setItems(names, false);

    int targetRow = -1;

    if (preferredFullLoopIndex >= 0)
        for (int row = 0; row < static_cast<int>(displayedLoops.size()); ++row)
            if (displayedLoops[static_cast<size_t>(row)] == preferredFullLoopIndex)
            {
                targetRow = row;
                break;
            }

    if (targetRow < 0 && !displayedLoops.empty())
        targetRow = 0;

    if (targetRow >= 0)
    {
        loopColumn->selectRow(targetRow);
    }
    else
    {
        selectedLoop = -1;
        selectedLoopFile = juce::File();
    }
}

void MidiBrowser::selectLoopFile(const juce::File &file)
{
    if (!file.existsAsFile())
        return;

    selectedLoopFile = file;
    setStatus("Selected: " + file.getFileName());
}

void MidiBrowser::selectLoop(int index)
{
    selectedLoop = -1;
    selectedLoopFile = juce::File();

    if (selectedPack >= 0 && selectedPack < static_cast<int>(packs.size()))
    {
        const auto &songs = packs[static_cast<size_t>(selectedPack)].songs;

        if (selectedSong >= 0 && selectedSong < static_cast<int>(songs.size()))
        {
            const auto &loops = songs[static_cast<size_t>(selectedSong)].loops;

            if (index >= 0 && index < static_cast<int>(displayedLoops.size()))
            {
                const int loopIndex = displayedLoops[static_cast<size_t>(index)];

                if (loopIndex >= 0 && loopIndex < static_cast<int>(loops.size()))
                {
                    selectedLoop = loopIndex;
                    selectedLoopFile = loops[static_cast<size_t>(loopIndex)].file;
                    setStatus("Selected: " + selectedLoopFile.getFileName());
                }
            }
        }
    }
}

void MidiBrowser::analyseLoop(LoopEntry &entry) const
{
    entry.readable = false;
    entry.hasBpm = false;
    entry.bpm = 0.0;
    entry.hasTimeSignature = false;
    entry.timeSigNumerator = 0;
    entry.timeSigDenominator = 0;
    entry.hasPreview = false;
    entry.previewNotes.clear();

    extractPathMetadata(entry.file,
                        root,
                        entry.hasBpm,
                        entry.bpm,
                        entry.hasTimeSignature,
                        entry.timeSigNumerator,
                        entry.timeSigDenominator);

    juce::MidiFile midi;
    juce::FileInputStream stream(entry.file);

    if (!stream.openedOk() || !midi.readFrom(stream))
        return;

    entry.readable = true;

    struct RawPreviewNote
    {
        double startTick = 0.0;
        double endTick = 0.0;
        int pitch = 0;
    };

    std::vector<RawPreviewNote> rawNotes;
    std::map<int, std::vector<double>> openNotes;
    double maxTick = 0.0;

    for (int track = 0; track < midi.getNumTracks(); ++track)
    {
        const auto *sequence = midi.getTrack(track);

        if (sequence == nullptr)
            continue;

        for (int event = 0; event < sequence->getNumEvents(); ++event)
        {
            const auto &message = sequence->getEventPointer(event)->message;

            if (!entry.hasBpm && message.isTempoMetaEvent())
            {
                const auto secondsPerQuarter = message.getTempoSecondsPerQuarterNote();

                if (secondsPerQuarter > 0.0)
                {
                    entry.bpm = 60.0 / secondsPerQuarter;
                    entry.hasBpm = true;
                }
            }

            if (!entry.hasTimeSignature && message.isTimeSignatureMetaEvent())
            {
                int numerator = 0;
                int denominator = 0;
                message.getTimeSignatureInfo(numerator, denominator);

                if (numerator > 0 && denominator > 0)
                {
                    entry.timeSigNumerator = numerator;
                    entry.timeSigDenominator = denominator;
                    entry.hasTimeSignature = true;
                }
            }

            const bool isNoteOn = message.isNoteOn() && message.getVelocity() > 0;
            const bool isNoteOff =
                message.isNoteOff() || (message.isNoteOn() && message.getVelocity() <= 0);

            if (!isNoteOn && !isNoteOff)
                continue;

            const double tick = message.getTimeStamp();

            if (tick < 0.0 || !std::isfinite(tick))
                continue;

            const int key = (message.getChannel() << 7) | message.getNoteNumber();
            maxTick = std::max(maxTick, tick);

            if (isNoteOn)
            {
                openNotes[key].push_back(tick);
            }
            else
            {
                const auto found = openNotes.find(key);

                if (found != openNotes.end() && !found->second.empty())
                {
                    const double startTick = found->second.back();
                    found->second.pop_back();

                    if (found->second.empty())
                        openNotes.erase(found);

                    if (tick >= startTick)
                    {
                        RawPreviewNote note;
                        note.startTick = startTick;
                        note.endTick = tick;
                        note.pitch = message.getNoteNumber();
                        rawNotes.push_back(note);
                    }
                }
            }
        }
    }

    // Close any hanging notes at the end of the loop.
    for (const auto &[key, starts] : openNotes)
    {
        for (const double startTick : starts)
        {
            RawPreviewNote note;
            note.startTick = startTick;
            note.endTick = std::max(startTick, maxTick);
            note.pitch = key & 0x7f;
            rawNotes.push_back(note);
        }
    }

    if (rawNotes.empty())
        return;

    std::sort(rawNotes.begin(),
              rawNotes.end(),
              [](const RawPreviewNote &a, const RawPreviewNote &b)
              {
                  if (a.startTick < b.startTick)
                      return true;
                  if (b.startTick < a.startTick)
                      return false;
                  if (a.pitch != b.pitch)
                      return a.pitch < b.pitch;
                  return a.endTick < b.endTick;
              });

    constexpr size_t maxPreviewNotes = 512;

    if (rawNotes.size() > maxPreviewNotes)
    {
        std::vector<RawPreviewNote> sampled;
        sampled.reserve(maxPreviewNotes);
        const double step = static_cast<double>(rawNotes.size())
                            / static_cast<double>(maxPreviewNotes);

        for (size_t i = 0; i < maxPreviewNotes; ++i)
        {
            const size_t index = std::min(rawNotes.size() - 1,
                                          static_cast<size_t>(static_cast<double>(i) * step));
            sampled.push_back(rawNotes[index]);
        }

        rawNotes = std::move(sampled);
    }

    entry.hasPreview = true;
    entry.previewNotes.reserve(rawNotes.size());

    if (maxTick <= 0.0)
    {
        for (const auto &note : rawNotes)
        {
            PreviewNote preview;
            preview.start = 0.0f;
            preview.length = 1.0f;
            preview.pitch = note.pitch;
            entry.previewNotes.push_back(preview);
        }

        return;
    }

    for (const auto &note : rawNotes)
    {
        PreviewNote preview;
        preview.pitch = note.pitch;
        preview.start = static_cast<float>(
            std::clamp(note.startTick / maxTick, 0.0, 0.98));
        preview.length = static_cast<float>(
            std::clamp((note.endTick - note.startTick) / maxTick, 0.025, 1.0));
        preview.length = std::min(preview.length, 1.0f - preview.start);
        entry.previewNotes.push_back(preview);
    }
}

bool MidiBrowser::loopMatchesFilters(const LoopEntry &entry) const
{
    if (minBpmFilter > 0.0 && entry.hasBpm && entry.bpm < minBpmFilter)
        return false;

    if (maxBpmFilter > 0.0 && entry.hasBpm && entry.bpm > maxBpmFilter)
        return false;

    if (timeSigFilterNumerator > 0 && timeSigFilterDenominator > 0 && entry.hasTimeSignature
        && (entry.timeSigNumerator != timeSigFilterNumerator
            || entry.timeSigDenominator != timeSigFilterDenominator))
        return false;

    return true;
}

bool MidiBrowser::songHasVisibleLoops(const SongEntry &song) const
{
    for (const auto &loop : song.loops)
        if (loopMatchesFilters(loop))
            return true;

    return false;
}

double MidiBrowser::parseBpmFilter(const juce::TextEditor &editor) const
{
    const auto text = editor.getText().trim();

    if (text.isEmpty())
        return 0.0;

    const double value = text.getDoubleValue();
    return value > 0.0 ? value : 0.0;
}

void MidiBrowser::applyFilters()
{
    minBpmFilter = parseBpmFilter(minBpmEditor);
    maxBpmFilter = parseBpmFilter(maxBpmEditor);

    timeSigFilterNumerator = 0;
    timeSigFilterDenominator = 0;

    const auto sigText = timeSigBox.getText().trim();
    const int slash = sigText.indexOfChar('/');

    if (slash > 0)
    {
        const int numerator = sigText.substring(0, slash).getIntValue();
        const int denominator = sigText.substring(slash + 1).getIntValue();

        if (numerator > 0 && denominator > 0)
        {
            timeSigFilterNumerator = numerator;
            timeSigFilterDenominator = denominator;
        }
    }

    rebuildFilteredLibrary();
}

void MidiBrowser::resetFilters()
{
    minBpmEditor.setText({}, false);
    maxBpmEditor.setText({}, false);
    timeSigBox.setSelectedId(1, juce::dontSendNotification);

    minBpmFilter = 0.0;
    maxBpmFilter = 0.0;
    timeSigFilterNumerator = 0;
    timeSigFilterDenominator = 0;

    rebuildFilteredLibrary();
    setStatus("Filters reset.");
}

void MidiBrowser::rebuildFilteredLibrary()
{
    if (selectedPack < 0 || selectedPack >= static_cast<int>(packs.size()))
        return;

    const auto &songs = packs[static_cast<size_t>(selectedPack)].songs;
    const int previousSong = selectedSong;
    const juce::File previousLoopFile = selectedLoopFile;

    juce::StringArray songNames;
    displayedSongs.clear();

    for (int i = 0; i < static_cast<int>(songs.size()); ++i)
    {
        if (!songHasVisibleLoops(songs[static_cast<size_t>(i)]))
            continue;

        displayedSongs.push_back(i);
        songNames.add(songs[static_cast<size_t>(i)].name);
    }

    songColumn->setItems(songNames, false);

    int songRow = -1;

    for (int row = 0; row < static_cast<int>(displayedSongs.size()); ++row)
        if (displayedSongs[static_cast<size_t>(row)] == previousSong)
        {
            songRow = row;
            break;
        }

    if (songRow < 0 && !displayedSongs.empty())
        songRow = 0;

    if (songRow >= 0)
    {
        selectedSong = displayedSongs[static_cast<size_t>(songRow)];
        songColumn->selectRowSilent(songRow);
    }
    else
    {
        selectedSong = -1;
    }

    juce::StringArray loopNames;
    displayedLoops.clear();

    if (selectedSong >= 0 && selectedSong < static_cast<int>(songs.size()))
    {
        const auto &loops = songs[static_cast<size_t>(selectedSong)].loops;

        for (int i = 0; i < static_cast<int>(loops.size()); ++i)
        {
            if (!loopMatchesFilters(loops[static_cast<size_t>(i)]))
                continue;

            displayedLoops.push_back(i);
            loopNames.add(displayNameForFile(loops[static_cast<size_t>(i)].file));
        }
    }

    loopColumn->setItems(loopNames, false);

    int loopRow = -1;

    if (selectedSong >= 0 && selectedSong < static_cast<int>(songs.size()) && previousLoopFile.existsAsFile())
    {
        const auto &loops = songs[static_cast<size_t>(selectedSong)].loops;

        for (int row = 0; row < static_cast<int>(displayedLoops.size()); ++row)
        {
            const int loopIndex = displayedLoops[static_cast<size_t>(row)];

            if (loopIndex >= 0 && loopIndex < static_cast<int>(loops.size())
                && loops[static_cast<size_t>(loopIndex)].file == previousLoopFile)
            {
                loopRow = row;
                break;
            }
        }
    }

    if (loopRow < 0 && !displayedLoops.empty())
        loopRow = 0;

    if (loopRow >= 0)
    {
        const auto &loops = songs[static_cast<size_t>(selectedSong)].loops;
        const auto &entry = loops[static_cast<size_t>(displayedLoops[static_cast<size_t>(loopRow)])];
        const bool fileChanged = entry.file != previousLoopFile;

        selectedLoop = displayedLoops[static_cast<size_t>(loopRow)];
        selectedLoopFile = entry.file;
        loopColumn->selectRowSilent(loopRow);

        if (fileChanged && (auditioning || auditionPaused))
            stopAudition();
    }
    else
    {
        selectedLoop = -1;
        selectedLoopFile = juce::File();

        if ((auditioning || auditionPaused) && previousLoopFile.existsAsFile())
            stopAudition();
    }

    repaint();
}

void MidiBrowser::paintLoopPreview(int displayedRow, juce::Graphics &g, juce::Rectangle<int> area, bool selected) const
{
    if (displayedRow < 0 || displayedRow >= static_cast<int>(displayedLoops.size()))
        return;

    if (selectedPack < 0 || selectedPack >= static_cast<int>(packs.size()))
        return;

    const auto &songs = packs[static_cast<size_t>(selectedPack)].songs;

    if (selectedSong < 0 || selectedSong >= static_cast<int>(songs.size()))
        return;

    const auto &loops = songs[static_cast<size_t>(selectedSong)].loops;
    const int loopIndex = displayedLoops[static_cast<size_t>(displayedRow)];

    if (loopIndex < 0 || loopIndex >= static_cast<int>(loops.size()))
        return;

    const auto &entry = loops[static_cast<size_t>(loopIndex)];
    const auto bounds = area.toFloat();

    if (area.getWidth() <= 0 || area.getHeight() <= 0)
        return;

    g.setColour(theme.trough.withAlpha(0.75f));
    g.fillRoundedRectangle(bounds, 2.0f);

    if (!entry.hasPreview || entry.previewNotes.empty())
    {
        g.setColour(theme.inkSoft.withAlpha(0.35f));
        const float y = std::floor(bounds.getCentreY());
        g.drawHorizontalLine(static_cast<int>(y), bounds.getX() + 4.0f, bounds.getRight() - 4.0f);
        return;
    }

    int minPitch = 127;
    int maxPitch = 0;

    for (const auto &note : entry.previewNotes)
    {
        minPitch = std::min(minPitch, note.pitch);
        maxPitch = std::max(maxPitch, note.pitch);
    }

    const bool singlePitch = maxPitch == minPitch;
    const float pitchSpan = static_cast<float>(std::max(1, maxPitch - minPitch));
    const float innerX = bounds.getX() + 1.0f;
    const float innerY = bounds.getY() + 1.0f;
    const float innerWidth = std::max(1.0f, bounds.getWidth() - 2.0f);
    const float innerHeight = std::max(1.0f, bounds.getHeight() - 2.0f);
    const float noteHeight =
        std::clamp(innerHeight / (pitchSpan + 1.0f) * 1.25f, 1.0f, innerHeight);

    g.setColour(selected ? theme.accentAlt : theme.accentAlt.withAlpha(0.7f));

    for (const auto &note : entry.previewNotes)
    {
        const float relativePitch =
            singlePitch
                ? 0.5f
                : std::clamp(static_cast<float>(note.pitch - minPitch) / pitchSpan, 0.0f, 1.0f);
        const float x = innerX + note.start * innerWidth;
        const float availableWidth = std::max(1.0f, innerX + innerWidth - x);
        const float width = std::min(std::max(1.5f, note.length * innerWidth), availableWidth);
        const float y =
            innerY + (1.0f - relativePitch) * (innerHeight - std::min(noteHeight, innerHeight));
        g.fillRoundedRectangle(x, y, width, std::min(noteHeight, innerHeight), 0.6f);
    }
}

bool MidiBrowser::buildRemap(const juce::File &source, Remap &remap) const
{
    remap.instrument.fill(-1);
    remap.targetNote.fill(-1);
    remap.mappedNotes = 0;
    remap.unmappedNotes = 0;

    juce::MidiFile midi;
    juce::FileInputStream stream(source);

    if (!stream.openedOk() || !midi.readFrom(stream))
    {
        return false;
    }

    std::vector<juce::String> kitNames;
    for (int i = 0; i < processor.getSampler().numInstruments(); ++i)
        kitNames.push_back(processor.getSampler().instrumentName(i));

    const auto requestedSource = sourceBox.getText().isNotEmpty()
                                     ? sourceBox.getText()
                                     : processor.getSettings().midiSourceProfile;
    const MapPreset *sourcePreset = nullptr;
    std::vector<MapPreset> presets = MidiMap::availablePresets();

    for (const auto &preset : presets)
        if (preset.name.equalsIgnoreCase(requestedSource))
            sourcePreset = &preset;

    if (sourcePreset == nullptr)
        for (const auto &preset : presets)
            if (preset.name.equalsIgnoreCase("General MIDI (extended)"))
                sourcePreset = &preset;

    if (sourcePreset == nullptr)
        for (const auto &preset : presets)
            if (preset.name.equalsIgnoreCase("General MIDI"))
                sourcePreset = &preset;

    if (sourcePreset == nullptr)
        return false;

    MapPreset sourceData = *sourcePreset;
    if (!sourcePreset->fileName.isEmpty())
    {
        juce::String error;
        if (!MidiMap::loadPresetFile(juce::File(sourcePreset->fileName), sourceData, error))
            return false;
    }

    if (processor.isMidiThruNoKit())
    {
        // No kit has been loaded. Use the source profile's note names and the
        // MIDI Thru destination map directly; there is no sampler instrument
        // index to resolve against.
        for (const auto &[note, name] : sourceData.noteToInstrumentName)
        {
            juce::ignoreUnused(name);
            if (note < 0 || note > 127)
                continue;

            const int target = processor.getMidiThruMappedNote(note);
            if (target >= 0)
            {
                remap.instrument[static_cast<size_t>(note)] = 0;
                remap.targetNote[static_cast<size_t>(note)] = target;
                ++remap.mappedNotes;
            }
            else
            {
                ++remap.unmappedNotes;
            }
        }
    }
    else
    {
        MidiMap sourceMap;
        sourceMap.applyPreset(sourceData, kitNames);

        for (int note = 0; note < 128; ++note)
        {
            const int instrument = sourceMap.instrumentForNote(note);

            if (instrument < 0 || instrument >= processor.getSampler().numInstruments())
                continue;

            const int target = processor.getMidiMap().noteForInstrument(instrument);

            if (target >= 0)
            {
                remap.instrument[static_cast<size_t>(note)] = instrument;
                remap.targetNote[static_cast<size_t>(note)] = target;
                ++remap.mappedNotes;
            }
            else
            {
                ++remap.unmappedNotes;
            }
        }
    }

    // Prefer the GM drum channel if the file uses it. Melodic-only files fall
    // back to all channels so percussion sketches still audition.
    for (int track = 0; track < midi.getNumTracks(); ++track)
    {
        if (const auto *sequence = midi.getTrack(track))
        {
            for (int event = 0; event < sequence->getNumEvents(); ++event)
            {
                const auto message = sequence->getEventPointer(event)->message;

                if (message.isNoteOn() && message.getChannel() == 10)
                {
                    remap.useChannel10 = true;
                    break;
                }
            }
        }

        if (remap.useChannel10)
            break;
    }

    return true;
}

void MidiBrowser::auditionSelected()
{
    if (auditionPaused)
    {
        resumeAudition();
        return;
    }

    if (!selectedLoopFile.existsAsFile())
    {
        setStatus("Select a loop first.", true);
        return;
    }

    stopAudition();

    Remap remap;
    if (!buildRemap(selectedLoopFile, remap))
    {
        setStatus("Could not read MIDI file.", true);
        return;
    }

    juce::MidiFile midi;
    juce::FileInputStream stream(selectedLoopFile);

    if (!stream.openedOk() || !midi.readFrom(stream))
    {
        setStatus("Could not read MIDI file.", true);
        return;
    }

    const double sourceBpm = fileBpm(midi);
    const double hostBpm = std::clamp(processor.getCurrentHostBpm(), 20.0, 300.0);
    const double speed = std::clamp(playbackSpeed, 0.5, 2.0);
    const double tempoScale = (sourceBpm / hostBpm) / speed;

    midi.convertTimestampTicksToSeconds();

    auditionEvents.clear();
    auditionLengthSeconds = 0.0;

    for (int track = 0; track < midi.getNumTracks(); ++track)
    {
        const auto *sequence = midi.getTrack(track);

        if (sequence == nullptr)
            continue;

        for (int event = 0; event < sequence->getNumEvents(); ++event)
        {
            const auto &message = sequence->getEventPointer(event)->message;
            const bool isNoteOff = message.isNoteOff()
                                   || (message.isNoteOn() && message.getVelocity() <= 0);
            const bool isNoteOn = message.isNoteOn() && message.getVelocity() > 0;

            if (!isNoteOn && !isNoteOff)
                continue;

            if (remap.useChannel10 && message.getChannel() != 10)
                continue;

            const auto note = message.getNoteNumber();
            const auto instrument = remap.instrument[static_cast<size_t>(note)];
            const auto target = remap.targetNote[static_cast<size_t>(note)];

            if (instrument < 0 || target < 0)
                continue;

            AuditionEvent audition;
            audition.timeSeconds =
                sequence->getEventPointer(event)->message.getTimeStamp() * tempoScale;
            audition.instrument = instrument;
            audition.note = target;
            audition.velocity = message.getFloatVelocity();
            audition.channel = message.getChannel();
            audition.noteOff = isNoteOff;
            auditionEvents.push_back(audition);

            if (isNoteOn)
                auditionLengthSeconds = std::max(auditionLengthSeconds, audition.timeSeconds);
        }
    }

    std::sort(auditionEvents.begin(),
              auditionEvents.end(),
              [](const AuditionEvent &a, const AuditionEvent &b)
              {
                  if (a.timeSeconds < b.timeSeconds)
                      return true;
                  if (b.timeSeconds < a.timeSeconds)
                      return false;

                  // At a loop boundary, release the old note before retriggering.
                  return a.noteOff && !b.noteOff;
              });

    if (auditionEvents.empty())
    {
        setStatus("No source-map notes matched the current kit mapping.", true);
        return;
    }

    auditionLoopSeconds = std::max(0.25, auditionLengthSeconds);
    auditionLengthSeconds = auditionLoopSeconds + 2.0;
    nextAuditionEvent = 0;
    auditionScheduleIteration = 0;
    auditionLastMidiThruIteration = 0;
    auditionPaused = false;
    pausedAtSeconds = 0.0;

    double startDelayMs = 0.0;

    if (processor.getCurrentHostIsPlaying())
    {
        const double ppq = processor.getCurrentHostPpqPosition();
        const double phase = ppq - std::floor(ppq);
        double beatsToNext = 1.0 - phase;

        if (beatsToNext < 0.05)
            beatsToNext += 1.0;

        startDelayMs = beatsToNext * 60000.0 / hostBpm;
    }

    auditionStartMs = juce::Time::getMillisecondCounterHiRes() + startDelayMs;
    auditioning = true;
    startTimerHz(120);
    updateTransportButtons();
    setStatus("Playing " + selectedLoopFile.getFileName() + " at " + juce::String(hostBpm, 1)
              + " BPM, " + juce::String(speed, 1) + "x (source " + sourceBox.getText() + ")"
              + (processor.isMidiThruNoKit() ? " -> MIDI Thru" : ""));
}

void MidiBrowser::pauseAudition()
{
    if (!auditioning || auditionPaused)
        return;

    pausedAtSeconds = (juce::Time::getMillisecondCounterHiRes() - auditionStartMs) / 1000.0;
    auditionPaused = true;
    stopTimer();

    // Look-ahead notes are cancelled by allNotesOff() above; rewind the
    // schedule cursor to the paused playhead so resume does not drop them.
    const bool looping = loopButton.getToggleState();
    const double safePaused = std::max(0.0, pausedAtSeconds);
    const double loopTime = (looping && auditionLoopSeconds > 0.0)
                                ? safePaused - std::floor(safePaused / auditionLoopSeconds) * auditionLoopSeconds
                                : safePaused;
    auditionScheduleIteration = (looping && auditionLoopSeconds > 0.0)
                                    ? static_cast<int>(std::floor(safePaused / auditionLoopSeconds))
                                    : 0;
    nextAuditionEvent = 0;
    while (nextAuditionEvent < static_cast<int>(auditionEvents.size())
           && auditionEvents[static_cast<size_t>(nextAuditionEvent)].timeSeconds < loopTime - 1.0e-4)
        ++nextAuditionEvent;
    processor.getSampler().allNotesOff();
    if (!midiThruHeldNotes.empty())
    {
        processor.queueMidiThruAllNotesOff();
        midiThruHeldNotes.clear();
    }
    updateTransportButtons();
    setStatus("Paused.");
}

void MidiBrowser::resumeAudition()
{
    if (!auditioning || !auditionPaused)
        return;

    auditionStartMs = juce::Time::getMillisecondCounterHiRes() - pausedAtSeconds * 1000.0;
    auditionPaused = false;
    startTimerHz(120);
    updateTransportButtons();
    setStatus("Playing.");
}

void MidiBrowser::stopAudition()
{
    stopTimer();
    auditioning = false;
    auditionPaused = false;
    nextAuditionEvent = 0;
    auditionScheduleIteration = 0;
    auditionLastMidiThruIteration = 0;
    pausedAtSeconds = 0.0;
    processor.getSampler().allNotesOff();
    if (!midiThruHeldNotes.empty())
    {
        processor.queueMidiThruAllNotesOff();
        midiThruHeldNotes.clear();
    }
    updateTransportButtons();
    setStatus("Stopped.");
}

void MidiBrowser::updateTransportButtons()
{
    pauseButton.setButtonText(auditionPaused ? "RESUME" : "PAUSE");
    pauseButton.setEnabled(auditioning);
    stopButton.setEnabled(auditioning || auditionPaused);
    repaint();
}

void MidiBrowser::timerCallback()
{
    if (!auditioning || auditionPaused)
        return;

    const double rawElapsed = (juce::Time::getMillisecondCounterHiRes() - auditionStartMs) / 1000.0;
    const bool looping = loopButton.getToggleState();
    const bool midiThruOnly = processor.isMidiThruNoKit();
    const double hostSampleRate = processor.getSampleRate() > 0.0 ? processor.getSampleRate() : 48000.0;
    auto &sampler = processor.getSampler();
    const int64_t nowSample = sampler.currentSamplePosition();

    // Keep MIDI Thru held notes tidy across loop boundaries. Internal sampler
    // hits are one-shots and are left to ring naturally.
    if (midiThruOnly && looping && auditionLoopSeconds > 0.0)
    {
        const int iteration =
            static_cast<int>(std::floor(std::max(0.0, rawElapsed) / auditionLoopSeconds));
        if (iteration != auditionLastMidiThruIteration)
        {
            if (!midiThruHeldNotes.empty())
            {
                processor.queueMidiThruAllNotesOff();
                midiThruHeldNotes.clear();
            }
            auditionLastMidiThruIteration = iteration;
        }
    }

    // Schedule internal sampler hits a little ahead of the wall clock using
    // absolute sample timestamps. This keeps fast loops tight even when the
    // message thread misses a timer tick while repainting the UI.
    const double lookAheadSeconds = midiThruOnly ? 0.0 : 0.075;
    const double horizon = rawElapsed + lookAheadSeconds;

    while (nextAuditionEvent >= 0)
    {
        if (nextAuditionEvent >= static_cast<int>(auditionEvents.size()))
        {
            if (!looping || auditionLoopSeconds <= 0.0)
                break;
            nextAuditionEvent = 0;
            ++auditionScheduleIteration;
        }

        const auto &event = auditionEvents[static_cast<size_t>(nextAuditionEvent)];
        const double eventAbs =
            static_cast<double>(auditionScheduleIteration) * auditionLoopSeconds + event.timeSeconds;
        if (eventAbs > horizon)
            break;

        if (midiThruOnly)
        {
            const int heldKey = (event.channel << 8) | event.note;
            if (event.noteOff)
            {
                if (midiThruHeldNotes.erase(heldKey) > 0)
                    processor.queueMidiThruNote(event.note, 0.0f, false, event.channel);
            }
            else
            {
                processor.queueMidiThruNote(event.note, event.velocity, true, event.channel);
                midiThruHeldNotes.insert(heldKey);
            }
        }
        else if (!event.noteOff)
        {
            // Resolve the note against the current map every time. Kit pieces
            // can be swapped while the loop is running, so a cached instrument
            // index would keep triggering the old sample set until restart.
            const int instrument = processor.getMidiMap().instrumentForNote(event.note);
            if (instrument >= 0)
            {
                const double delta = eventAbs - rawElapsed;
                const int64_t targetSample =
                    nowSample + static_cast<int64_t>(std::llround(delta * hostSampleRate));
                sampler.noteOn(instrument,
                               event.note,
                               event.velocity,
                               std::max(nowSample, targetSample));
            }
        }
        ++nextAuditionEvent;
    }

    if (!looping && rawElapsed > auditionLengthSeconds)
    {
        auditioning = false;
        stopTimer();
        updateTransportButtons();
        setStatus("Audition finished.");
    }
}

juce::File MidiBrowser::exportSelected()
{
    if (!selectedLoopFile.existsAsFile())
    {
        setStatus("Select a loop first.", true);
        return {};
    }

    Remap remap;
    if (!buildRemap(selectedLoopFile, remap))
    {
        setStatus("Could not read MIDI file.", true);
        return {};
    }

    if (remap.mappedNotes == 0)
    {
        setStatus("No source-map notes matched the current kit mapping.", true);
        return {};
    }

    juce::MidiFile input;
    juce::FileInputStream inputStream(selectedLoopFile);

    if (!inputStream.openedOk() || !input.readFrom(inputStream))
    {
        setStatus("Could not read MIDI file.", true);
        return {};
    }

    juce::MidiFile output;
    output.setTicksPerQuarterNote(input.getTimeFormat() > 0 ? input.getTimeFormat() : 960);

    const double hostBpm = std::clamp(processor.getCurrentHostBpm(), 20.0, 300.0);
    const double speed = std::clamp(playbackSpeed, 0.5, 2.0);
    const int microsecondsPerQuarter = juce::roundToInt(60000000.0 / hostBpm);
    int exportedNotes = 0;

    for (int track = 0; track < input.getNumTracks(); ++track)
    {
        const auto *sequence = input.getTrack(track);
        juce::MidiMessageSequence outTrack;

        if (track == 0)
            outTrack.addEvent(juce::MidiMessage::tempoMetaEvent(microsecondsPerQuarter), 0.0);

        if (sequence != nullptr)
        {
            for (int event = 0; event < sequence->getNumEvents(); ++event)
            {
                const auto *eventPointer = sequence->getEventPointer(event);
                auto message = eventPointer->message;

                if (message.isTempoMetaEvent())
                    continue;

                if ((message.isNoteOn() || message.isNoteOff())
                    && (!remap.useChannel10 || message.getChannel() == 10))
                {
                    const auto sourceNote = message.getNoteNumber();
                    const auto target = remap.targetNote[static_cast<size_t>(sourceNote)];

                    if (target < 0)
                        continue;

                    message.setNoteNumber(target);
                    ++exportedNotes;
                }

                // MidiMessageSequence::addEvent adds the supplied offset to the
                // message's existing timestamp, so clear it first.
                message.setTimeStamp(0.0);
                outTrack.addEvent(message, eventPointer->message.getTimeStamp() / speed);
            }

            outTrack.updateMatchedPairs();
        }

        output.addTrack(outTrack);
    }

    const auto exportDir = juce::File::getSpecialLocation(juce::File::userHomeDirectory)
                               .getChildFile(".cache")
                               .getChildFile(config::CONFIG_DIR_NAME)
                               .getChildFile("midi_exports");
    exportDir.createDirectory();

    juce::String baseName = "loop";

    if (selectedPack >= 0 && selectedPack < static_cast<int>(packs.size()))
        baseName = sanitise(packs[static_cast<size_t>(selectedPack)].name) + "_" + sanitise(selectedLoopFile.getFileNameWithoutExtension());

    if (baseName.isEmpty())
        baseName = "loop";

    auto targetFile = exportDir.getChildFile(baseName + ".mid");
    targetFile.deleteFile();

    if (auto outputStream = targetFile.createOutputStream())
        output.writeTo(*outputStream);

    if (!targetFile.existsAsFile())
    {
        setStatus("Could not write exported MIDI.", true);
        return {};
    }

    setStatus("Export ready: " + juce::String(exportedNotes) + " notes -> " + targetFile.getFileName());
    return targetFile;
}

void MidiBrowser::startExportDrag(juce::Component *source)
{
    const auto file = exportSelected();

    if (file.existsAsFile() && onExportDrag)
        onExportDrag(source, file);
}

void MidiBrowser::setStatus(const juce::String &text, bool warning)
{
    statusText = text;
    statusIsWarning = warning;
    repaint();
}

void MidiBrowser::paint(juce::Graphics &g)
{
    g.fillAll(theme.background);

    g.setColour(theme.ink);
    g.setFont(displayFont(30.0f));
    g.drawText("MIDI LOOP BROWSER", juce::Rectangle<int>(20, 8, 360, 34), juce::Justification::centredLeft, false);

    g.setColour(theme.inkSoft);
    g.setFont(uiFont(10.5f));
    g.drawFittedText(root.getFullPathName(),
                     juce::Rectangle<int>(20, 41, getWidth() - 420, 15),
                     juce::Justification::centredLeft,
                     1,
                     0.8f);

    g.setColour(theme.accent);
    g.setFont(uiFont(9.5f).boldened());
    g.drawText("SYNC: " + juce::String(std::clamp(processor.getCurrentHostBpm(), 20.0, 300.0), 1) + " BPM  |  "
                   + juce::String(std::clamp(playbackSpeed, 0.5, 2.0), 1) + "x",
               getWidth() - 320,
               41,
               160,
               15,
               juce::Justification::centredRight,
               false);

    g.setColour(theme.inkSoft);
    g.setFont(uiFont(8.5f).boldened());
    g.drawText("BPM", juce::Rectangle<int>(16, 66, 38, 24),
               juce::Justification::centredLeft, false);
    g.drawText("TIME SIG", juce::Rectangle<int>(188, 66, 58, 24),
               juce::Justification::centredLeft, false);
    g.drawText("-", juce::Rectangle<int>(110, 66, 12, 24),
               juce::Justification::centred, false);
    g.drawText("SOURCE MAP", juce::Rectangle<int>(16, getHeight() - 71, 100, 12),
               juce::Justification::centredLeft, false);
    g.drawText("SPEED", juce::Rectangle<int>(204, getHeight() - 71, 64, 12),
               juce::Justification::centredLeft, false);

    g.setColour(statusIsWarning ? theme.warning : theme.inkSoft);
    g.setFont(uiFont(10.0f));
    g.drawFittedText(statusText,
                     juce::Rectangle<int>(20, getHeight() - 21, getWidth() - 40, 16),
                     juce::Justification::centredLeft,
                     1,
                     0.8f);

    g.setColour(theme.panelEdge);
    g.drawHorizontalLine(60, 20.0f, static_cast<float>(getWidth() - 20));
    g.drawHorizontalLine(94, 20.0f, static_cast<float>(getWidth() - 20));
    g.drawHorizontalLine(getHeight() - 84, 20.0f, static_cast<float>(getWidth() - 20));
}

void MidiBrowser::resized()
{
    auto b = getLocalBounds();

    closeButton.setBounds(getWidth() - 146, 12, 128, 28);
    chooseButton.setBounds(getWidth() - 146 - 8 - 146, 12, 146, 28);
    rescanButton.setBounds(chooseButton.getX() - 8 - 86, 12, 86, 28);

    minBpmEditor.setBounds(56, 66, 54, 24);
    maxBpmEditor.setBounds(124, 66, 54, 24);
    timeSigBox.setBounds(248, 66, 76, 24);
    resetFiltersButton.setBounds(334, 66, 104, 24);

    auto columns = b.withTrimmedTop(100).withTrimmedBottom(100).reduced(16, 0);
    const int gap = 10;
    const int columnWidth = std::max(120, (columns.getWidth() - gap * 2) / 3);

    packColumn->setBounds(columns.removeFromLeft(columnWidth));
    columns.removeFromLeft(gap);
    songColumn->setBounds(columns.removeFromLeft(columnWidth));
    columns.removeFromLeft(gap);
    loopColumn->setBounds(columns.removeFromLeft(columnWidth));

    const int buttonY = getHeight() - 52;
    sourceBox.setBounds(16, buttonY, 180, 28);
    speedBox.setBounds(204, buttonY, 64, 28);
    playButton.setBounds(276, buttonY, 58, 28);
    pauseButton.setBounds(342, buttonY, 68, 28);
    stopButton.setBounds(418, buttonY, 56, 28);
    loopButton.setBounds(482, buttonY, 56, 28);
    exportButton.setBounds(546, buttonY, 104, 28);
}

} // namespace glorp
