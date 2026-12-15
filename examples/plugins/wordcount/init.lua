-- Otter example eager plugin: word and line counts for the focused buffer.
-- Loaded at startup (no triggers); run the command from M-x.
-- @permissions: ui_control

otter.command.register("wordcount", {
  description = "Count words, lines and bytes in the focused buffer",
  category = "examples",
  handler = function()
    -- Reading the buffer needs no permission; only posting the toast does.
    local doc = otter.editor.focused_doc()
    if not doc then
      otter.message.post("warn", "wordcount: no focused buffer", {
        source = "wordcount",
      })
      return
    end
    -- text_in_range copies the whole buffer; %S+ counts non-space runs.
    local text = doc:text_in_range(0, doc:byte_length())
    local words = 0
    for _ in text:gmatch("%S+") do
      words = words + 1
    end
    otter.message.post(
      "info",
      string.format("%d words, %d lines, %d bytes", words, doc:line_count(),
                    doc:byte_length()),
      { source = "wordcount" })
  end,
})
