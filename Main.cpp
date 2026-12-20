#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <algorithm>
#include <array>
#include <functional>
#include <iterator>
#include <map>
#include <vector>

namespace {
juce::String utf8(const char* value) { return juce::String::fromUTF8(value); }

constexpr std::array<int, 2> rates { 44100, 88200 };
constexpr int firstLatencyColumn = 4;
constexpr int resetColumn = firstLatencyColumn + static_cast<int>(rates.size());

int latencyIndex(int column)
{
    const int index = column - firstLatencyColumn;
    return index >= 0 && index < static_cast<int>(rates.size()) ? index : -1;
}

juce::String rateLabel(size_t index)
{
    return juce::String(rates[index] / 1000.0, 1).replaceCharacter('.', ',') + utf8(" кГц");
}
constexpr int blockSize = 512;
constexpr auto workerFlag = "--scan-bundle";

int scanBundle(const juce::String& path, const juce::File& result)
{
    juce::VST3PluginFormat format;
    juce::OwnedArray<juce::PluginDescription> types;
    format.findAllTypesForFile(types, path);
    juce::XmlElement output("scan");
    for (const auto* type : types)
    {
        auto* row = output.createNewChildElement("plugin");
        row->setAttribute("name", type->name);
        row->setAttribute("vendor", type->manufacturerName);
        row->setAttribute("category", type->category);
        for (const auto rate : rates)
        {
            juce::String error;
            auto instance = static_cast<juce::AudioPluginFormat&>(format)
                                .createInstanceFromDescription(*type, rate, blockSize, error);
            if (instance == nullptr)
                continue;

            instance->prepareToPlay(rate, blockSize);
            row->setAttribute("hz" + juce::String(rate), instance->getLatencySamples());
            instance->releaseResources();
        }
    }
    return output.writeTo(result) ? 0 : 1;
}

struct Row
{
    juce::String name, vendor, category, path;
    std::array<int, rates.size()> samples {};
};

juce::String cleanCategory(juce::String category)
{
    category = category.trim();
    return category.startsWithIgnoreCase("Fx|") ? category.substring(3).trim() : category;
}

bool matchesFilters(const Row& row, const std::array<juce::String, 3>& queries,
                    const std::array<bool, 3>& chosen = {})
{
    const auto matches = [&](const juce::String& value, size_t i)
    {
        if (queries[i].isEmpty())
            return true;
        return chosen[i] ? value.equalsIgnoreCase(queries[i]) : value.containsIgnoreCase(queries[i]);
    };
    return matches(row.name, 0) && matches(row.vendor, 1) && matches(row.category, 2);
}

constexpr int maxSuggestions = 7;

juce::StringArray completeFilter(const std::vector<Row>& rows, int column, const juce::String& prefix)
{
    juce::StringArray values;
    if (prefix.isEmpty() || (column != 1 && column != 2))
        return values;
    for (const auto& row : rows)
    {
        const auto& value = column == 1 ? row.vendor : row.category;
        if (value.startsWithIgnoreCase(prefix))
            values.addIfNotAlreadyThere(value, true);
    }
    values.sort(true);
    while (values.size() > maxSuggestions)
        values.remove(values.size() - 1);
    return values;
}

juce::String rowCountText(int visible, int total)
{
    return utf8("Показано ") + juce::String(visible) + utf8(" из ") + juce::String(total);
}

juce::File pluginCacheFile()
{
   #if JUCE_WINDOWS
    return juce::File::getSpecialLocation(juce::File::windowsLocalAppData)
        .getChildFile("VST3 Latency").getChildFile("scan-cache.xml");
   #else
    return juce::File::getSpecialLocation(juce::File::userHomeDirectory)
        .getChildFile("Library/Application Support/VST3 Latency/scan-cache.xml");
   #endif
}
}

#include "Export.h"

namespace {
juce::String bundleSignature(const juce::File& bundle)
{
    juce::StringArray metadata;
    const auto record = [&](const juce::File& file)
    {
        metadata.add(file.getRelativePathFrom(bundle) + "\t"
                     + juce::String(file.getSize()) + "\t"
                     + juce::String(file.getLastModificationTime().toMilliseconds()));
    };
    record(bundle);
    for (const auto& entry : juce::RangedDirectoryIterator(
             bundle, true, "*", juce::File::findFiles, juce::File::FollowSymlinks::noCycles))
        record(entry.getFile());
    metadata.sort(false);
    return juce::String::toHexString(metadata.joinIntoString("\n").hashCode64());
}

class FilterEditor final : public juce::TextEditor
{
public:
    bool keyPressed(const juce::KeyPress& key) override
    {
        return (handleKey && handleKey(key)) || juce::TextEditor::keyPressed(key);
    }
    std::function<bool(const juce::KeyPress&)> handleKey;
};

class FilterHeader final : public juce::TableHeaderComponent,
                           private juce::TableHeaderComponent::Listener
{
public:
    static constexpr int titleHeight = 28, filterHeight = 32;

    FilterHeader()
    {
        setLookAndFeel(&theme);
        addListener(this);
        addAndMakeVisible(filterRow);
        for (auto& field : fields)
            filterRow.addChildComponent(field);
        filterRow.addAndMakeVisible(resetButton);
        resetButton.setEnabled(false);
        for (size_t rate = 0; rate < rates.size(); ++rate)
        {
            for (size_t direction = 0; direction < 2; ++direction)
            {
                auto& button = sortButtons[rate][direction];
                const bool ascending = direction == 0;
                const auto label = rateLabel(rate) + (ascending ? utf8(": по возрастанию")
                                                                 : utf8(": по убыванию"));
                button.setButtonText(ascending ? utf8("↑") : utf8("↓"));
                button.setTitle(label);
                button.setTooltip(label);
                button.setColour(juce::TextButton::buttonOnColourId, juce::Colour(0xff285680));
                button.setClickingTogglesState(false);
                filterRow.addChildComponent(button);
            }
        }
    }

    ~FilterHeader() override
    {
        removeListener(this);
        setLookAndFeel(nullptr);
    }

    void moved() override { if (onLayout) onLayout(); }
    void resized() override
    {
        juce::TableHeaderComponent::resized();
        filterRow.setBounds(0, titleHeight, getWidth(), filterHeight);
        for (size_t i = 0; i < fields.size(); ++i)
        {
            const auto area = filterCell(static_cast<int>(i) + 1);
            fields[i].setVisible(!area.isEmpty());
            fields[i].setBounds(area);
        }

        const auto resetArea = filterCell(resetColumn);
        resetButton.setVisible(!resetArea.isEmpty());
        resetButton.setBounds(resetArea);
        for (size_t i = 0; i < rates.size(); ++i)
        {
            auto area = filterCell(firstLatencyColumn + static_cast<int>(i));
            const bool visible = !area.isEmpty();
            sortButtons[i][0].setVisible(visible);
            sortButtons[i][1].setVisible(visible);
            auto left = area.removeFromLeft(area.getWidth() / 2);
            sortButtons[i][0].setBounds(left.withTrimmedRight(2));
            sortButtons[i][1].setBounds(area.withTrimmedLeft(2));
        }
        if (onLayout)
            onLayout();
    }

    void selectLatencyDirection(int column, bool ascending)
    {
        for (size_t i = 0; i < rates.size(); ++i)
        {
            const bool current = latencyIndex(column) == static_cast<int>(i);
            sortButtons[i][0].setToggleState(current && ascending, juce::dontSendNotification);
            sortButtons[i][1].setToggleState(current && !ascending, juce::dontSendNotification);
        }
    }

    std::array<FilterEditor, 3> fields;
    juce::TextButton resetButton { utf8("Сбросить фильтры") };
    std::array<std::array<juce::TextButton, 2>, rates.size()> sortButtons;
    std::function<void()> onLayout;

private:
    juce::Rectangle<int> filterCell(int column) const
    {
        const auto index = getIndexOfColumnId(column, true);
        return index < 0 ? juce::Rectangle<int>{}
                         : getColumnPosition(index).withY(0).withHeight(filterHeight).reduced(3);
    }

    class Theme final : public juce::LookAndFeel_V4
    {
    public:
        void drawTableHeaderBackground(juce::Graphics& g, juce::TableHeaderComponent& header) override
        {
            g.fillAll(header.findColour(juce::TableHeaderComponent::backgroundColourId));
            g.setColour(juce::Colours::black.withAlpha(0.35f));
            g.fillRect(0, titleHeight - 1, header.getWidth(), 1);
            g.fillRect(0, titleHeight + filterHeight - 1, header.getWidth(), 1);
        }

        void drawTableHeaderColumn(juce::Graphics& g, juce::TableHeaderComponent& header,
                                   const juce::String& name, int id, int width, int height,
                                   bool over, bool down, int flags) override
        {
            juce::LookAndFeel_V4::drawTableHeaderColumn(g, header, name, id, width,
                juce::jmin(height, titleHeight), over, down, flags);
        }
    };

    void tableColumnsChanged(juce::TableHeaderComponent*) override { resized(); }
    void tableColumnsResized(juce::TableHeaderComponent*) override { resized(); }
    void tableSortOrderChanged(juce::TableHeaderComponent*) override {}
    void tableColumnDraggingChanged(juce::TableHeaderComponent*, int) override { resized(); }

    Theme theme;
    juce::Component filterRow;
};

class Results final : public juce::Component,
                      private juce::TableListBoxModel,
                      private juce::Timer
{
public:
    Results()
    {
        setColour(juce::ResizableWindow::backgroundColourId, juce::Colour(0xff171b22));
        table.setModel(this);
        table.setRowHeight(32);
        auto newHeader = std::make_unique<FilterHeader>();
        filterHeader = newHeader.get();
        table.setHeader(std::move(newHeader));
        table.setHeaderHeight(FilterHeader::titleHeight + FilterHeader::filterHeight);
        auto& header = *filterHeader;
        header.addColumn(utf8("Плагин"), 1, 208, 123);
        header.addColumn(utf8("Производитель"), 2, 150, 110);
        header.addColumn(utf8("Категория"), 3, 144, 96);
        header.addColumn({}, resetColumn, 146, 146, 146, juce::TableHeaderComponent::visible);
        for (size_t i = 0; i < rates.size(); ++i)
        {
            const int column = firstLatencyColumn + static_cast<int>(i);
            header.addColumn(rateLabel(i), column, 120, 94);
            for (size_t direction = 0; direction < 2; ++direction)
                header.sortButtons[i][direction].onClick = [this, column, direction]
                {
                    const bool ascending = direction == 0;
                    filterHeader->setSortColumnId(column, ascending);
                    sortOrderChanged(column, ascending);
                };
        }
        header.setStretchToFitActive(true);
        header.setSortColumnId(1, true);
        const std::array<juce::String, 3> filterLabels {
            utf8("Плагин"), utf8("Производитель"), utf8("Категория")
        };
        for (size_t i = 0; i < header.fields.size(); ++i)
        {
            auto& field = header.fields[i];
            field.setName(filterLabels[i]);
            field.setTitle(filterLabels[i]);
            field.setTextToShowWhenEmpty(i == 0 ? utf8("Введите название") : utf8("Введите первую букву"),
                                         juce::Colours::lightgrey);
            field.onTextChange = [this, i]
            {
                chosenFilters[i] = false;
                updateVisibleRows();
                if (i != 0 && filterHeader->fields[i].hasKeyboardFocus(true))
                    showSuggestions(static_cast<int>(i));
            };
            field.onFocusLost = [this, i]
            {
                if (suggestionField == static_cast<int>(i))
                    closeSuggestions();
            };
            if (i != 0)
                field.handleKey = [this, i](const juce::KeyPress& key)
                {
                    return suggestionKey(static_cast<int>(i), key);
                };
        }
        addAndMakeVisible(table);
        addChildComponent(suggestionBox);
        suggestionBox.setAlwaysOnTop(true);
        for (size_t i = 0; i < suggestionButtons.size(); ++i)
        {
            auto& button = suggestionButtons[i];
            button.setWantsKeyboardFocus(false);
            button.setMouseClickGrabsKeyboardFocus(false);
            button.setClickingTogglesState(false);
            button.onClick = [this, i] { chooseSuggestion(static_cast<int>(i)); };
            suggestionBox.addChildComponent(button);
        }
        header.onLayout = [this] { positionSuggestions(); };
        header.resetButton.onClick = [this] { resetFilters(); };
        status.setJustificationType(juce::Justification::centredLeft);
        details.setText(utf8("В ячейках указаны миллисекунды и сэмплы. «—» означает, что задержку получить не удалось."),
                        juce::dontSendNotification);
        status.setColour(juce::Label::textColourId, juce::Colours::white);
        details.setColour(juce::Label::textColourId, juce::Colours::white);
        addAndMakeVisible(refreshButton);
        refreshButton.onClick = [this] { beginScan(); };
        addAndMakeVisible(status);
        addAndMakeVisible(details);
        addAndMakeVisible(saveText);
        addAndMakeVisible(saveExcel);
        saveText.setEnabled(false);
        saveExcel.setEnabled(false);
        saveText.onClick = [this] { exportResults(false); };
        saveExcel.onClick = [this] { exportResults(true); };
        beginScan();
    }

    static bool checkFilterLayout()
    {
        Results view;
        view.setSize(860, 560);
        auto& header = *view.filterHeader;
        const auto aligned = [&]
        {
            for (int id = 1; id <= 3; ++id)
            {
                auto& field = header.fields[static_cast<size_t>(id - 1)];
                const auto index = header.getIndexOfColumnId(id, true);
                if (index < 0 || !field.isVisible())
                    return false;
                const auto position = view.table.getLocalArea(&field, field.getLocalBounds());
                const auto column = header.getColumnPosition(index);
                if (position.getX() != header.getX() + column.getX() + 3
                    || position.getWidth() != column.getWidth() - 6
                    || position.getY() != header.getY() + FilterHeader::titleHeight + 3)
                    return false;
            }
            for (size_t i = 0; i < rates.size(); ++i)
            {
                const int index = header.getIndexOfColumnId(firstLatencyColumn + static_cast<int>(i), true);
                if (index < 0)
                    return false;
                const auto column = header.getColumnPosition(index);
                const auto& up = header.sortButtons[i][0];
                const auto& down = header.sortButtons[i][1];
                if (!up.isVisible() || !down.isVisible() || up.getX() < column.getX()
                    || up.getRight() >= down.getX() || down.getRight() > column.getRight()
                    || up.getY() != header.fields[0].getY() || down.getY() != up.getY())
                    return false;
            }
            return view.table.getHeaderHeight() == FilterHeader::titleHeight + FilterHeader::filterHeight;
        };
        if (!aligned() || !header.resetButton.isVisible() || header.resetButton.isEnabled()
            || header.resetButton.getX() <= header.fields[2].getRight()
            || header.resetButton.getY() != header.fields[2].getY())
            return false;
        header.moveColumn(3, 0);
        header.setColumnWidth(2, 185);
        view.setSize(930, 560);
        header.resized();
        if (!aligned())
            return false;

        view.rows = { { "Tube", "Example", "Delay", {}, {} },
                      { "Tape", "Example Audio", "Delay|Stereo", {}, {} } };
        header.fields[1].setText("e", false);
        view.updateVisibleRows();
        view.showSuggestions(1);
        if (!view.suggestionBox.isVisible() || view.suggestions.size() != 2
            || !view.suggestionKey(1, juce::KeyPress(juce::KeyPress::downKey))
            || !view.suggestionKey(1, juce::KeyPress(juce::KeyPress::returnKey))
            || header.fields[1].getText() != "Example" || view.visibleRows.size() != 1
            || view.suggestionBox.isVisible())
            return false;
        header.fields[2].setText("d", false);
        view.showSuggestions(2);
        if (!view.suggestionBox.isVisible()
            || !view.suggestionKey(2, juce::KeyPress(juce::KeyPress::escapeKey))
            || view.suggestionBox.isVisible())
            return false;

        view.sortOrderChanged(2, false);
        header.fields[0].setText("tube", false);
        view.updateVisibleRows();
        view.showSuggestions(2);
        if (view.visibleRows.size() != 1 || !header.resetButton.isEnabled() || !view.suggestionBox.isVisible())
            return false;
        header.resetButton.onClick();
        if (!std::all_of(header.fields.begin(), header.fields.end(),
                         [](const auto& field) { return field.getText().isEmpty(); })
            || view.chosenFilters[1] || view.suggestionBox.isVisible() || header.resetButton.isEnabled()
            || view.visibleRows.size() != 2 || view.sortColumn != 2 || view.sortAscending
            || view.visibleRows.front().vendor != "Example Audio")
            return false;

        view.rows = { { "Tape A", "Example", "Delay", {}, { 2, 40 } },
                      { "Tape B", "Example", "Delay", {}, { 10, 4 } },
                      { "Tape C", "Example", "Delay", {}, { -1, -1 } },
                      { "Reverb", "Another", "Reverb", {}, { 0, 0 } } };
        header.fields[0].setText("Tape", false);
        const auto checkSort = [&](size_t rate, size_t direction, const char* first)
        {
            auto& button = header.sortButtons[rate][direction];
            button.onClick();
            return button.getToggleState() && view.visibleRows.size() == 3
                && view.visibleRows.front().name == first && view.visibleRows.back().name == "Tape C"
                && header.getSortColumnId() == firstLatencyColumn + static_cast<int>(rate)
                && header.isSortedForwards() == (direction == 0);
        };
        return checkSort(0, 0, "Tape A") && checkSort(0, 1, "Tape B")
            && checkSort(1, 0, "Tape B") && checkSort(1, 1, "Tape A");
    }

    ~Results() override
    {
        stopTimer();
        filterHeader->onLayout = nullptr;
        filterHeader->resetButton.onClick = nullptr;
        for (auto& pair : filterHeader->sortButtons)
            for (auto& button : pair)
                button.onClick = nullptr;
        for (auto& field : filterHeader->fields)
        {
            field.onTextChange = nullptr;
            field.onFocusLost = nullptr;
            field.handleKey = nullptr;
        }
        if (worker != nullptr)
        {
            if (worker->isRunning())
                worker->kill();
            else
                recordResult();
        }
        result.deleteFile();
        table.setModel(nullptr);
    }

    void resized() override
    {
        auto area = getLocalBounds().reduced(16);
        auto toolbar = area.removeFromTop(32);
        refreshButton.setBounds(toolbar.removeFromLeft(102).reduced(3));
        saveExcel.setBounds(toolbar.removeFromRight(108).reduced(3));
        saveText.setBounds(toolbar.removeFromRight(108).reduced(3));
        status.setBounds(toolbar);
        details.setBounds(area.removeFromBottom(30));
        table.setBounds(area);
        positionSuggestions();
    }

    void paint(juce::Graphics& graphics) override
    {
        graphics.fillAll(findColour(juce::ResizableWindow::backgroundColourId));
    }

private:
    static constexpr int suggestionHeight = 26;

    void resetFilters()
    {
        closeSuggestions();
        for (auto& field : filterHeader->fields)
            field.setText({}, false);
        chosenFilters.fill(false);
        updateVisibleRows();
    }

    void closeSuggestions()
    {
        suggestionField = -1;
        activeSuggestion = -1;
        suggestions.clear();
        suggestionBox.setVisible(false);
    }

    void positionSuggestions()
    {
        if (suggestionField < 0 || suggestions.isEmpty())
            return;
        auto& field = filterHeader->fields[static_cast<size_t>(suggestionField)];
        if (!field.isVisible())
        {
            closeSuggestions();
            return;
        }
        auto anchor = getLocalArea(&field, field.getLocalBounds()).getIntersection(table.getBounds());
        const int room = getHeight() - anchor.getBottom() - 5;
        if (anchor.isEmpty() || room < suggestionHeight)
        {
            suggestionBox.setVisible(false);
            return;
        }
        const int limit = juce::jmin(suggestions.size(), room / suggestionHeight);
        const int width = juce::jmin(juce::jmax(anchor.getWidth(), 190), getWidth() - anchor.getX() - 4);
        suggestionBox.setBounds(anchor.getX(), anchor.getBottom(), width, limit * suggestionHeight);
        for (int i = 0; i < maxSuggestions; ++i)
        {
            auto& button = suggestionButtons[static_cast<size_t>(i)];
            button.setVisible(i < limit);
            if (i < limit)
                button.setBounds(0, i * suggestionHeight, width, suggestionHeight);
        }
        if (activeSuggestion >= limit)
            activeSuggestion = limit - 1;
        updateSuggestionSelection();
        suggestionBox.setVisible(true);
    }

    void updateSuggestionSelection()
    {
        for (int i = 0; i < maxSuggestions; ++i)
            suggestionButtons[static_cast<size_t>(i)].setToggleState(i == activeSuggestion,
                                                                    juce::dontSendNotification);
    }

    void showSuggestions(int column)
    {
        const auto nextSuggestions = completeFilter(rows, column,
            filterHeader->fields[static_cast<size_t>(column)].getText().trim());
        if (nextSuggestions.isEmpty())
        {
            closeSuggestions();
            return;
        }
        if (suggestionField != column || suggestions != nextSuggestions)
            activeSuggestion = -1;
        suggestionField = column;
        suggestions = nextSuggestions;
        for (int i = 0; i < suggestions.size(); ++i)
            suggestionButtons[static_cast<size_t>(i)].setButtonText(suggestions[i]);
        positionSuggestions();
    }

    void chooseSuggestion(int index)
    {
        if (!suggestionBox.isVisible() || suggestionField < 0 || index < 0
            || index >= suggestionBox.getHeight() / suggestionHeight)
            return;
        const auto column = static_cast<size_t>(suggestionField);
        const auto value = suggestions[index];
        closeSuggestions();
        auto& field = filterHeader->fields[column];
        field.setText(value, false);
        field.moveCaretToEnd();
        chosenFilters[column] = true;
        updateVisibleRows();
    }

    bool suggestionKey(int column, const juce::KeyPress& key)
    {
        if (column != suggestionField || !suggestionBox.isVisible())
            return false;
        const int code = key.getKeyCode();
        const int limit = suggestionBox.getHeight() / suggestionHeight;
        if (code == juce::KeyPress::escapeKey)
            closeSuggestions();
        else if (code == juce::KeyPress::downKey || code == juce::KeyPress::upKey)
        {
            const int direction = code == juce::KeyPress::downKey ? 1 : -1;
            activeSuggestion = activeSuggestion < 0 ? (direction > 0 ? 0 : limit - 1)
                                                   : (activeSuggestion + direction + limit) % limit;
            updateSuggestionSelection();
        }
        else if (code == juce::KeyPress::returnKey || code == juce::KeyPress::tabKey)
            chooseSuggestion(juce::jmax(0, activeSuggestion));
        else
            return false;
        return true;
    }

    int getNumRows() override { return static_cast<int>(visibleRows.size()); }

    void paintRowBackground(juce::Graphics& graphics, int row, int, int, bool selected) override
    {
        graphics.fillAll(juce::Colour(selected ? 0xff284664
                                               : row % 2 == 0 ? 0xff1e2530 : 0xff242d39));
    }

    void paintCell(juce::Graphics& graphics, int row, int column,
                   int width, int height, bool) override
    {
        if (!juce::isPositiveAndBelow(row, getNumRows()) || column == resetColumn)
            return;

        const auto& item = visibleRows[static_cast<size_t>(row)];
        juce::String value;
        if (column >= 1 && column <= 3)
            value = column == 1 ? item.name : column == 2 ? item.vendor : item.category;
        else if (const int rate = latencyIndex(column); rate >= 0)
        {
            const auto index = static_cast<size_t>(rate);
            const auto samples = item.samples[index];
            value = samples < 0 ? utf8("—")
                                : juce::String(1000.0 * samples / rates[index], 3)
                                      .replaceCharacter('.', ',')
                                      + utf8(" мс (") + juce::String(samples) + ")";
        }
        graphics.setColour(juce::Colours::white);
        graphics.drawText(value, 8, 0, width - 16, height,
                          column <= 3 ? juce::Justification::centredLeft
                                      : juce::Justification::centredRight, true);
    }

    juce::String getCellTooltip(int row, int column) override
    {
        return column != resetColumn && juce::isPositiveAndBelow(row, getNumRows())
                   ? visibleRows[static_cast<size_t>(row)].path : juce::String();
    }

    void sortOrderChanged(int column, bool ascending) override
    {
        if ((column < 1 || column > 3) && latencyIndex(column) < 0)
            return;
        filterHeader->selectLatencyDirection(column, ascending);
        if (sortColumn == column && sortAscending == ascending)
            return;
        sortColumn = column;
        sortAscending = ascending;
        refresh();
    }

    void exportResults(bool excel)
    {
        if (chooser != nullptr)
            return;

        const auto extension = excel ? ".xlsx" : ".txt";
        const auto suggested = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory)
                                   .getChildFile(juce::String("VST3 Latency") + extension);
        chooser = std::make_unique<juce::FileChooser>(utf8("Сохранить результаты"), suggested,
                                                       juce::String("*") + extension);
        chooser->launchAsync(juce::FileBrowserComponent::saveMode
                                 | juce::FileBrowserComponent::canSelectFiles
                                 | juce::FileBrowserComponent::warnAboutOverwriting,
                             [this, excel](const juce::FileChooser& dialog)
        {
            const auto destination = dialog.getResult();
            if (destination != juce::File() && !saveResults(destination, visibleRows, excel))
                juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon,
                    utf8("Ошибка экспорта"), utf8("Не удалось сохранить результаты."), {}, this);
            chooser.reset();
        });
    }

    void refresh()
    {
        std::stable_sort(rows.begin(), rows.end(), [this](const Row& left, const Row& right)
        {
            int order = 0;
            if (sortColumn == 1)
                order = left.name.compareNatural(right.name);
            else if (sortColumn == 2)
                order = left.vendor.compareNatural(right.vendor);
            else if (sortColumn == 3)
                order = left.category.compareNatural(right.category);
            else if (const int rate = latencyIndex(sortColumn); rate >= 0)
            {
                const auto index = static_cast<size_t>(rate);
                const int a = left.samples[index], b = right.samples[index];
                if ((a < 0) != (b < 0))
                    return b < 0;
                order = (a > b) - (a < b);
            }
            return sortAscending ? order < 0 : order > 0;
        });
        updateVisibleRows();
        if (suggestionField >= 0)
            showSuggestions(suggestionField);
    }

    void updateVisibleRows()
    {
        const auto& fields = filterHeader->fields;
        const std::array<juce::String, 3> queries {
            fields[0].getText().trim(), fields[1].getText().trim(), fields[2].getText().trim()
        };
        filterHeader->resetButton.setEnabled(std::any_of(fields.begin(), fields.end(),
            [](const auto& field) { return field.getText().isNotEmpty(); }));
        visibleRows.clear();
        std::copy_if(rows.begin(), rows.end(), std::back_inserter(visibleRows), [&](const Row& row)
        {
            return matchesFilters(row, queries, chosenFilters);
        });
        if (refreshButton.isEnabled())
            updateScanSummary();
        table.updateContent();
        table.repaint();
    }

    void updateScanSummary()
    {
        auto summary = signatures.empty()
                           ? utf8("В стандартных папках VST3 плагины не найдены.")
                           : rowCountText(getNumRows(), static_cast<int>(rows.size()));
        if (cacheWriteFailed)
            summary += utf8(" · кэш не сохранён");
        status.setText(summary, juce::dontSendNotification);
        saveText.setEnabled(!visibleRows.empty());
        saveExcel.setEnabled(!visibleRows.empty());
    }

    void appendRows(const juce::XmlElement& scan, const juce::String& path)
    {
        for (auto* plugin : scan.getChildIterator())
        {
            Row row;
            row.name = plugin->getStringAttribute("name");
            row.vendor = plugin->getStringAttribute("vendor");
            row.category = cleanCategory(plugin->getStringAttribute("category"));
            row.path = path;
            for (size_t i = 0; i < rates.size(); ++i)
                row.samples[i] = plugin->getIntAttribute("hz" + juce::String(rates[i]), -1);
            rows.push_back(std::move(row));
        }
    }

    void writeCache()
    {
        if (auto directory = cacheFile.getParentDirectory().createDirectory(); directory.failed())
        {
            cacheWriteFailed = true;
            return;
        }
        juce::TemporaryFile temporary(cacheFile);
        cacheWriteFailed = !cache.writeTo(temporary.getFile())
                           || !temporary.overwriteTargetFileWithTemporary();
    }

    void loadCache()
    {
        auto saved = cache.getNumChildElements() > 0
                         ? std::make_unique<juce::XmlElement>(cache)
                         : juce::parseXML(cacheFile);
        cache.deleteAllChildElements();
        if (saved == nullptr || !saved->hasTagName("vst3LatencyCache1"))
            return;

        for (auto* entry : saved->getChildIterator())
        {
            const auto path = entry->getStringAttribute("path");
            const auto signature = signatures.find(path);
            if (signature != signatures.end() && entry->getNumChildElements() > 0
                && entry->getStringAttribute("signature") == signature->second)
            {
                appendRows(*entry, path);
                cache.addChildElement(new juce::XmlElement(*entry));
                paths.removeString(path);
            }
        }
        writeCache();
    }

    void recordResult()
    {
        auto xml = worker->getExitCode() == 0 ? juce::parseXML(result) : nullptr;
        const auto path = paths[next - 1];
        if (xml != nullptr && xml->hasTagName("scan") && xml->getNumChildElements() > 0)
        {
            appendRows(*xml, path);
            const auto signature = signatures.at(path);
            if (bundleSignature(juce::File(path)) == signature)
            {
                xml->setAttribute("path", path);
                xml->setAttribute("signature", signature);
                cache.addChildElement(xml.release());
                writeCache();
            }
        }
        else
            recordFailure();
        result.deleteFile();
        refresh();
    }

    void recordFailure()
    {
        Row row;
        row.path = paths[next - 1];
        row.name = juce::File(row.path).getFileNameWithoutExtension();
        row.vendor = utf8("Ошибка загрузки");
        row.samples.fill(-1);
        rows.push_back(std::move(row));
    }

    void beginScan()
    {
        refreshButton.setEnabled(false);
        saveText.setEnabled(false);
        saveExcel.setEnabled(false);
        status.setText(utf8("Проверка установленных VST3…"), juce::dontSendNotification);
        scanPending = true;
        startTimer(50);
    }

    void timerCallback() override
    {
        if (scanPending)
        {
            juce::VST3PluginFormat format;
            auto installed = format.searchPathsForPlugins(format.getDefaultLocationsToSearch(), true, false);
            installed.removeDuplicates(false);
            std::map<juce::String, juce::String> current;
            for (const auto& path : installed)
                current.emplace(path, bundleSignature(juce::File(path)));
            paths = std::move(installed);
            signatures = std::move(current);
            next = 0;
            rows.clear();
            loadCache();
            refresh();
            scanPending = false;
        }
        if (worker != nullptr)
        {
            if (worker->isRunning())
            {
                if (juce::Time::getMillisecondCounterHiRes() < deadline)
                    return;
                worker->kill();
                recordFailure();
                result.deleteFile();
                refresh();
            }
            else
                recordResult();
            worker.reset();
        }
        if (next >= paths.size())
        {
            updateScanSummary();
            stopTimer();
            refreshButton.setEnabled(true);
            return;
        }

        const auto path = paths[next++];
        status.setText(utf8("Сканирование ") + juce::String(next) + utf8(" из ")
                           + juce::String(paths.size()) + utf8(" · ") + juce::File(path).getFileName(),
                       juce::dontSendNotification);
        result = juce::File::createTempFile(".xml");
        worker = std::make_unique<juce::ChildProcess>();
        const juce::StringArray command {
            juce::File::getSpecialLocation(juce::File::currentExecutableFile).getFullPathName(),
            workerFlag, path, result.getFullPathName()
        };
        if (!worker->start(command, 0))
        {
            worker.reset();
            result.deleteFile();
            recordFailure();
            refresh();
        }
        deadline = juce::Time::getMillisecondCounterHiRes() + 30000.0;
    }

    juce::TableListBox table;
    juce::Label status, details;
    juce::TextButton refreshButton { utf8("Обновить") };
    juce::TextButton saveText { utf8("Сохранить TXT") };
    juce::TextButton saveExcel { utf8("Сохранить Excel") };
    FilterHeader* filterHeader = nullptr;
    juce::Component suggestionBox;
    std::array<juce::TextButton, maxSuggestions> suggestionButtons;
    std::array<bool, 3> chosenFilters {};
    juce::StringArray suggestions;
    int suggestionField = -1, activeSuggestion = -1;
    std::vector<Row> rows, visibleRows;
    juce::StringArray paths;
    std::map<juce::String, juce::String> signatures;
    juce::XmlElement cache { "vst3LatencyCache1" };
    const juce::File cacheFile = pluginCacheFile();
    bool cacheWriteFailed = false;
    std::unique_ptr<juce::ChildProcess> worker;
    juce::File result;
    double deadline = 0;
    int next = 0, sortColumn = 1;
    bool sortAscending = true, scanPending = false;
    std::unique_ptr<juce::FileChooser> chooser;
};

class Window final : public juce::DocumentWindow
{
public:
    Window() : DocumentWindow("VST3 Latency", juce::Colour(0xff171b22), allButtons)
    {
        setUsingNativeTitleBar(true);
        setContentOwned(new Results, false);
        setResizable(true, false);
        setResizeLimits(830, 280, 2400, 1600);
        centreWithSize(940, 560);
        setVisible(true);
    }

    void closeButtonPressed() override { juce::JUCEApplication::getInstance()->systemRequestedQuit(); }
};

class App final : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override { return "VST3 Latency"; }
    const juce::String getApplicationVersion() override { return "1.1.0"; }

    bool moreThanOneInstanceAllowed() override { return true; }

    void initialise(const juce::String&) override
    {
        const auto args = getCommandLineParameterArray();
        if (args.size() == 3 && args[0] == workerFlag)
        {
            setApplicationReturnValue(scanBundle(args[1], juce::File(args[2])));
            quit();
            return;
        }
        if (args.size() == 1 && args[0] == "--check-filter-layout")
        {
            setApplicationReturnValue(Results::checkFilterLayout() ? 0 : 1);
            quit();
            return;
        }
        if (args.size() == 1 && args[0] == "--check-filters")
        {
            const Row delay { "Tape Delay", "Example", cleanCategory("Fx|Delay"), {}, { 441, 882 } };
            const Row other { "Tape Delay", "Example Audio", cleanCategory("Fx|Delay|Stereo"), {}, { 0, 0 } };
            const Row duplicate { "Reverb", "example", cleanCategory("Instrument|Piano"), {}, { 0, 0 } };
            const std::vector<Row> testRows { other, duplicate, delay };
            const auto vendors = completeFilter(testRows, 1, "e");
            const auto categories = completeFilter(testRows, 2, "D");
            const std::array<juce::String, 3> queries { "tape", "EXAMPLE", "delay" };
            const bool ok = matchesFilters(delay, queries) && matchesFilters(other, queries)
                            && !matchesFilters(other, queries, { false, true, true })
                            && matchesFilters(delay, queries, { false, true, true })
                            && matchesFilters(other, {}) && !matchesFilters(delay, { "missing", {}, {} })
                            && cleanCategory("fx|Reverb") == "Reverb"
                            && cleanCategory("Instrument|Piano") == "Instrument|Piano"
                            && vendors.size() == 2 && vendors[0].equalsIgnoreCase("Example")
                            && vendors[1] == "Example Audio"
                            && categories.size() == 2 && categories[0] == "Delay" && categories[1] == "Delay|Stereo"
                            && completeFilter(testRows, 2, {}).isEmpty()
                            && completeFilter(testRows, 0, "t").isEmpty()
                            && rowCountText(1, 2) == utf8("Показано 1 из 2")
                            && rowCountText(0, 2) == utf8("Показано 0 из 2");
            setApplicationReturnValue(ok ? 0 : 1);
            quit();
            return;
        }
        if (args.size() == 2 && args[0] == "--check-export")
        {
            const juce::File directory(args[1]);
            const std::vector<Row> example {
                { "Test & XML", "Example", cleanCategory("Fx|Delay"), {}, { 441, 882 } }
            };
            const bool saved = saveResults(directory.getChildFile("results.txt"), example, false)
                               && saveResults(directory.getChildFile("results.xlsx"), example, true);
            setApplicationReturnValue(saved ? 0 : 1);
            quit();
            return;
        }
        window = std::make_unique<Window>();
    }

    void shutdown() override { window.reset(); }

private:
    std::unique_ptr<Window> window;
};
}

START_JUCE_APPLICATION(App)
