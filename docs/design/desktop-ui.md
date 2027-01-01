# Desktop UI visual design

How the desktop UI looks. What each page contains and does is settled in
[#70](https://github.com/bliu217/sentinel/issues/70); this document does not change that.

- [`theme.css`](theme.css) holds the colours, type and shared sizes for both themes. Import it into the app. Do not copy
  values out of it or add colours beside it.
- [`mockups/index.html`](mockups/index.html) shows every page and state. Open it in a browser and choose a page and
  state in the bottom bar, or use the address, such as `#history/deleted`. Its data is invented and its code is not
  for production.

Where this document and a mockup disagree, this document is right.

## Direction

A minimal dashboard with enough information at a glance. The base is shades of black and white. Vivid colour appears
only where it carries meaning: metrics, recording states and anomalies. Buttons and selection are black or white, except
that the button confirming a deletion is red.

- **Themes.** Light and dark, following the Windows setting. There is no switch in the app.
- **Cards.** Rounded cards on a plain background, without shadows. One **main card** per page has a slightly
  different base shade, `--card-main`:

  | Page | Main card |
  | --- | --- |
  | Dashboard | Status |
  | History | System chart |
  | Anomaly | Replay chart |
  | Investigation report | Summary |
  | Settings | Sentinel's status and Start |

  While monitoring is `Failed`, the failure card is the main card.
- **Type.** Geist everywhere. Geist Mono for percentages, clock times that change, and commands. Both ship in
  [`fonts/`](fonts/), because the app loads no remote content.
- **Commands.** Anything the user types, such as `sentinel stop`, is in Geist Mono on a `--code` background, so that it
  stands out from the sentence around it.
- **Density.** 14px body text, list rows of at least 36px, and charts as wide as their card.

## Layout

- Designed for 1280×800, down to 960×600.
- The sidebar is 212px wide and shows the recording state under the name, in words as well as colour. It collapses to a
  56px strip of icons with tooltips, and the app remembers the choice. Collapsed, the state is its dot, whose shape
  also differs by state, and one icon stands for the investigations; selecting it opens the sidebar.
- The right panel is a 44px strip with one button. Opened, it is 300px wide and pushes the page aside rather than
  covering it.
- Settings cards are stacked: heading, explanation, then the control below it, never to its right.
- Cards that sit side by side stack when the page area is 900px wide or less.

The Settings version card has a note that upgrade instructions are on GitHub, with a button that opens
[Install and upgrade](https://github.com/bliu217/sentinel#install-and-upgrade) in the user's browser.

## Colour

### Recording states and gap causes

The same colour and pattern everywhere: uptime bar, charts, lists and legends.

| State | Colour | Pattern |
| --- | --- | --- |
| Recording | Green | Solid |
| Stopped normally (`OwnerStopped`) | Blue | Light fill with a strong line on top |
| PC asleep (`Suspension`) | Grey | Dots |
| Ended unexpectedly (`OwnerInterrupted`), failed to save (`Recovery`), or `Recovering` or `Failed` now | Red | Diagonal stripes |
| No records | None | Empty outline |

While monitoring is `Recovering` or `Failed`, charts and the uptime bar are red from the last saved tick until now, and the
list has a row that says "Still not recording". Nothing has saved that gap yet, so the page works it out from the status.

Dots and stripes repeat every 6px (`--pattern-size`), and stripes run at 45 degrees.

The patterns are required. To someone with red-green colour blindness, this green and red look almost the same.
On the uptime bar, a red part is drawn at least 5px tall and the day gets a red triangle under it, so that a short
failure is not missed.

### Metrics

CPU is purple and memory is orange. Teal is reserved for GPU (#69).

Shade shows usage, on the same fixed 0 to 100% scale everywhere. Higher is darker in the light theme and brighter in
the dark theme. Lines change smoothly from `--cpu-low` to `--cpu-high`. Bars use four steps, `--cpu-1` to `--cpu-4`,
changing at 10%, 25% and 50%. Memory has the same set. A number or a bar length always accompanies the shade.

On a chart, each line is also named at its right end, so that colour is not the only difference between CPU and memory.

Text is never orange or any other metric colour. A coloured mark beside the text carries the meaning.

### Anomalies

Anomalies are shaded areas behind the lines, explained by a legend. Their names are not written on the chart.

| Anomaly | Mark |
| --- | --- |
| High CPU, finished | Darker purple shading |
| High memory, finished | Darker orange shading |
| Either, still happening | Lighter shading, up to now |
| Either, end not observed | Lighter shading, up to the last saved tick |
| Sampling delay | One solid red vertical line |

- Shading is at least 3px wide, so that a short episode still shows on a long range.
- Where a CPU and a memory episode overlap, CPU takes the top half and memory the bottom half.
- Hovering names the anomaly and says "ongoing" or "end not observed". The list beside the chart says the same in
  words, so the shades are never the only difference.
- A solid red line is a sampling delay. A striped red area is missing recording.
- On the Dashboard, an anomaly happening now also has a banner under the status card that describes it in plain
  words: "High CPU right now. CPU has been at 90% or more for 4 minutes. The busiest process group is cl.exe, at 71%."
  It states what was measured and never a cause. The Anomaly page has a shorter one.

## Save to investigation

The button on History and Anomaly opens a dialog with the page's time range and a choice: a new investigation or an existing
one. Choosing a new one continues to the New investigation dialog with the range filled in.

## Charts

- CPU and memory share one 0 to 100% axis, labelled at 0, 50 and 100%.
- A gap breaks the line and shows its cause's pattern. It is never zero and never joined across.
- Hovering shows a line, the time and the values. Dragging zooms in, and double-clicking goes back.
- Stretches with only summaries are drawn in 5-minute steps, with "Detail deleted to save space" over them and a line
  where the detail begins. Stretches still being summarized say "Older history is being prepared".

### Top process groups

Over a period, groups are ranked by CPU time (`CpuTime`) or memory. The CPU figure is the group's share of all CPU time in
the period (`cpuPercentOfRange`), so a group that was busy for a short time does not lead. In a replay, which shows one
moment, the figure is the group's CPU at that moment. On History, each group says "Always tracked" or offers to be.

### Comparing process groups

Each group has its own thin chart row. All rows share one time axis and one scale, and hovering follows across them.
Highlighted groups come first, with a filled star, in the metric's colour. The others are grey. This works for 20
groups, where 20 coloured lines on one chart would not.

Where a group was not saved, its row has a dashed line, and hovering says "Not in the top groups". The line says
nothing about the group's usage.

### Replay

- The page opens paused at the episode's peak. A sampling delay opens at its moment.
- The playhead is a black or white line with a round handle. It can be dragged anywhere on the chart. With the chart
  focused, the arrow keys move it one step and Page Up and Page Down move it 30.
- **Slow**, **Medium** and **Fast** play 1, 2 and 5 steps a second. Medium is the default. Percentages change no faster
  than that, because at 20 a second they could not be read.
- The playhead, clock and percentages always show the same step. While playing, rows change order at most twice a
  second. Paused or dragged, they reorder at once.
- With reduced motion set in Windows, rows change place without sliding.

## When something is missing

Nothing is left blank, and nothing missing is drawn as zero.

| Level | Used for | Looks like |
| --- | --- | --- |
| Whole page | Sentinel not running; a damaged investigation | One main card replaces the page. Not running has a Start button. |
| Card at the top | `Failed` | A red-outlined card with the reason and what to do. History that can still be read stays below it. |
| Inside the status card | Recovering | "Recovering", with the attempt number. Values are labelled with their time instead of "now". |
| Inside a card | No records, process data missing, a query that timed out, "Not saved in this investigation" | A short sentence where the content would be, with an action if there is one. |
| Beside the control that failed | A failed start, save, copy or rename; an invalid value; an investigation in use | See below. |
| On the chart | Detail deleted, summaries being prepared | A label over that stretch. |

**When an action fails**, a red mark and one or two sentences appear under the control or card it came from: what failed, why,
and what is still true, such as "The limit is still 2,048 MiB". What the user typed stays. Where trying again can help, the
button says "Try again". There are no error pop-ups that disappear by themselves.

`Failed` needs a restart, and the UI cannot stop Sentinel. The card therefore tells the user to run `sentinel stop`,
and its Start button works once Sentinel has stopped.

## Libraries

- **Components:** shadcn/ui on Base UI, with Tailwind. `theme.css` uses shadcn's colour names and declares its colours
  to Tailwind. The future chat panel will use the same components.
- **Charts:** uPlot. In a comparison drawing the same charts, it and ECharts looked nearly identical and both were fast
  enough, but uPlot added 52 KB against 640 KB, minified. The gaps, shading, playhead and tooltip are drawn by us.
  shadcn's own chart component is not used, because it brings in a third library, Recharts.
- **Uptime bar:** plain SVG.
