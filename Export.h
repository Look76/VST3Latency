#pragma once

namespace {
juce::String xmlPart(juce::String body)
{
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>" + body;
}

bool saveResults(const juce::File& file, const std::vector<Row>& rows, size_t rate)
{
    if (rate >= rates.size())
        return false;

    const juce::StringArray headers { utf8("Плагин"), utf8("Производитель"), utf8("Категория"),
                                     utf8("Задержка, мс (") + rateLabel(rate) + ")" };
    juce::XmlElement worksheet("worksheet");
    worksheet.setAttribute("xmlns", "http://schemas.openxmlformats.org/spreadsheetml/2006/main");
    auto* sheet = worksheet.createNewChildElement("sheetData");
    const auto appendText = [](juce::XmlElement& row, const juce::String& text)
    {
        auto* cell = row.createNewChildElement("c");
        cell->setAttribute("t", "inlineStr");
        auto* value = cell->createNewChildElement("is")->createNewChildElement("t");
        value->setAttribute("xml:space", "preserve");
        value->addTextElement(text);
    };

    auto* heading = sheet->createNewChildElement("row");
    for (const auto& label : headers)
        appendText(*heading, label);

    for (const auto& result : rows)
    {
        auto* row = sheet->createNewChildElement("row");
        appendText(*row, result.name);
        appendText(*row, result.vendor);
        appendText(*row, result.category);
        auto* cell = row->createNewChildElement("c");
        const int samples = result.samples[rate];
        if (samples >= 0)
        {
            cell->setAttribute("s", 1);
            cell->createNewChildElement("v")->addTextElement(latencyText(samples, rate));
        }
    }

    juce::ZipFile::Builder archive;
    const auto add = [&](const char* name, const juce::String& contents)
    {
        archive.addEntry(new juce::MemoryInputStream(contents.toRawUTF8(),
                                                    contents.getNumBytesAsUTF8(), true),
                         6, name, juce::Time::getCurrentTime());
    };
    add("[Content_Types].xml", xmlPart(R"xml(<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Default Extension="xml" ContentType="application/xml"/><Override PartName="/xl/workbook.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml"/><Override PartName="/xl/worksheets/sheet1.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml"/><Override PartName="/xl/styles.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml"/></Types>)xml"));
    add("_rels/.rels", xmlPart(R"xml(<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="xl/workbook.xml"/></Relationships>)xml"));
    add("xl/workbook.xml", xmlPart(R"xml(<workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main" xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><sheets><sheet name="VST3 Latency" sheetId="1" r:id="rId1"/></sheets></workbook>)xml"));
    add("xl/_rels/workbook.xml.rels", xmlPart(R"xml(<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet" Target="worksheets/sheet1.xml"/><Relationship Id="rId2" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles" Target="styles.xml"/></Relationships>)xml"));
    add("xl/worksheets/sheet1.xml", worksheet.toString());
    add("xl/styles.xml", xmlPart(R"xml(
<styleSheet xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main">
  <fonts count="1"><font><sz val="11"/><name val="Calibri"/></font></fonts>
  <fills count="2"><fill><patternFill patternType="none"/></fill><fill><patternFill patternType="gray125"/></fill></fills>
  <borders count="1"><border><left/><right/><top/><bottom/><diagonal/></border></borders>
  <cellStyleXfs count="1"><xf numFmtId="0" fontId="0" fillId="0" borderId="0"/></cellStyleXfs>
  <cellXfs count="2">
    <xf numFmtId="0" fontId="0" fillId="0" borderId="0" xfId="0"/>
    <xf numFmtId="2" fontId="0" fillId="0" borderId="0" xfId="0" applyNumberFormat="1"/>
  </cellXfs>
  <cellStyles count="1"><cellStyle name="Normal" xfId="0" builtinId="0"/></cellStyles>
</styleSheet>)xml"));

    juce::TemporaryFile temporary(file);
    {
        juce::FileOutputStream output(temporary.getFile());
        if (!output.openedOk() || !archive.writeToStream(output, nullptr))
            return false;
        output.flush();
        if (output.getStatus().failed())
            return false;
    }
    return temporary.overwriteTargetFileWithTemporary();
}
}
