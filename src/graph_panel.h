#ifndef GRAPH_PANEL_H
#define GRAPH_PANEL_H

#include <wx/wx.h>
#include <wx/dcbuffer.h>
#include <vector>
#include <string>

// Number of data points stored in the rolling buffer.
static const int kGraphHistorySize = 60;

// Value formatting mode - controls how the header readout is formatted so it
// matches the web dashboard (load "26.5%", temp "52 C", RAM "13.8 GB").
// TokPerSec has no unit suffix: the Tokens/s panel names the unit in its
// title, so the readout is a plain number with one decimal ("61.3").
enum class GraphYMode { Auto, Percent, Gigabytes, Celsius, Watts, TokPerSec };

// Monospace UI font for the chart readouts, the section titles and the LLM
// statistics block. pixelHeight is the wanted glyph box height in DEVICE
// PIXELS: the layout (GUI and web) is measured in pixels, so the label sizes
// must not drift through a point/pixel conversion.
//
// wxGTK is the exception and is handled inside the function: wxWidgets 3.0
// feeds a pixel font size to Pango scaled by the DPI a second time (a 13 px
// font turns into a 62..250 pt one), pango_font_description_set_size() then
// fails its 'size >= 0' assertion, cairo cannot create the scaled font
// ("error occurred in libfreetype") and GTK aborts drawing for the whole
// widget subtree - which is what left the charts blank under WSLg. Expressing
// the same height in points at the 96 dpi reference is safe on every port.
wxFont MakeUiFont(int pixelHeight, bool bold = false);

// Custom panel that draws a single time-series chart in the web-dashboard
// style: rounded chart canvas, 4-level horizontal grid only, gradient fill
// under a 2 px anti-aliased line. A red palette is used once the last value
// exceeds the configured alarm threshold (e.g. temperature > 80 C).
class GraphPanel : public wxPanel
{
public:
    // title - label shown above the chart (e.g. "Load").
    // yLabel - unit suffix for the header readout (e.g. "%", "C", "W").
    GraphPanel(wxWindow* parent, const wxString& title, const wxString& yLabel);

    // Append a new data point. Older points are discarded to keep history at kGraphHistorySize.
    void AddPoint(double value);

    // Extra text appended to the header readout, after the value and dimmed
    // (the LLM Tokens/s strip shows "avg 35.2" there - the average is not a
    // point of the plotted series, so only the caller knows it). Pass an empty
    // string to remove it.
    void SetExtraReadout(const wxString& text);

    // Clear the buffer (called on start or reset).
    void Clear();

    // Fix the Y axis to the range [minVal, maxVal] (linear scale).
    // Call before the first points are added.
    void SetYRange(double minVal, double maxVal);

    // Switch the Y axis back to automatic data-driven scaling (0..max).
    void ResetYRange();

    // Draw the line red once the last value is strictly greater than threshold.
    // Pass a negative value to disable the alarm coloring.
    void SetAlarmThreshold(double threshold);

    // When true, draw the line in purple (Task Manager GPU style). CPU / RAM
    // graphs keep the default blue; GPU graphs switch to purple here.
    void SetPurple(bool on);

    // Use a custom color for the line and gradient fill. Overrides purple/blue logic.
    void SetColor(const wxColour& color);

    // Set the chart canvas background color (replaces theme-based card bg).
    void SetBgColor(const wxColour& color);

    // Set the color painted behind the title row and around the canvas -
    // should match the section card color so the panel blends into its card.
    void SetSectionColor(const wxColour& color);

    // Set the value formatting mode.
    void SetYMode(GraphYMode mode);
    wxString FormatValue(double val) const;

protected:
    void OnPaint(wxPaintEvent& evt);
    void OnSize(wxSizeEvent& evt);

    wxDECLARE_EVENT_TABLE();

private:
    // Blend a foreground color over a background color (manual alpha).
    static wxColour Blend(const wxColour& fg, const wxColour& bg, double alpha);

    wxString  m_title;
    wxString  m_yLabel;
    // Dim text shown after the header value (see SetExtraReadout).
    wxString  m_extraReadout;
    std::vector<double> m_data;
    wxSize  m_clientSize;

    // Fixed Y axis range (used when m_fixedRange is true).
    bool    m_fixedRange = false;
    double  m_fixedMin   = 0.0;
    double  m_fixedMax   = 100.0;

    // Alarm threshold: last value above it switches the line to red.
    double  m_alarmThreshold = -1.0;

    // When true, use purple (GPU style) instead of blue (CPU/RAM style).
    bool    m_purple = false;

    // Custom color override (empty = use purple/blue default).
    wxColour m_color;
    bool     m_hasColor = false;

    // Chart canvas background color override (false = use theme card bg).
    wxColour m_bgColor;
    bool     m_hasBg = false;

    // Section card background behind the title row (false = theme card bg).
    wxColour m_sectionColor;
    bool     m_hasSectionBg = false;

    // Value formatting mode.
    GraphYMode m_yMode = GraphYMode::Auto;
};

#endif // GRAPH_PANEL_H
