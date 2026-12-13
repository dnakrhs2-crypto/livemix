// Only in the instrumented dual-load probe, after the pixel and PTS oracle.
const std::array tables{take.recordedVideo(0), take.recordedVideo(1)};
check(tables[0] && tables[1], "Missing mux packet table");
const auto confirmed = take.logicalLength();
juce::Array<juce::var> opens;
background([&]
{
    MediaIndex index;
    for (int i = 0; i < 10; ++i)
    {
        const auto start = qpcNow();
        for (const auto& table : tables)
        {
            const auto opened = index.openVideo(table->file, Fs, table.get(), confirmed);
            check(opened->reusedPackets, "Final MP4 packet table rejected");
        }
        opens.add(1000.0 * (qpcNow() - start) / qpcFrequency());
    }
    for (const auto& table : tables)
    {
        const auto scan = index.openVideo(table->file, Fs);
        check(table->packets.size() == scan->packets.size(), "MP4 packet count differs");
        for (size_t i = 0; i < table->packets.size(); ++i)
        {
            const auto& a = table->packets[i]; const auto& b = scan->packets[i];
            check(a.pts == b.pts && a.dts == b.dts && a.duration == b.duration && a.offset == b.offset
                && a.bytes == b.bytes && a.keyframe == b.keyframe && a.idr == b.idr, "MP4 scan differs from capture");
        }
    }
});
jsonSet(result, "recordedIndexMs", opens);
