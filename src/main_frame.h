#ifndef MAIN_FRAME_H
#define MAIN_FRAME_H

#include <wx/wx.h>
#include <wx/sizer.h>
#include <deque>
#include <unordered_map>
#include <wx/timer.h>
#include <map>
#include "metrics_api.h"
#include "graph_panel.h"
#include "app_config.h"

// Main application window. Resizable, contains CPU / RAM / GPU metric panels.

// Command IDs for custom menu items (wxID_HIGHEST+100 block is used by View).
enum
{
    ID_HTTP_TOGGLE = wxID_HIGHEST + 900,
    // View -> Super I/O fan probe. Kept outside the wxID_HIGHEST+100 block the
    // View toggles allocate sequentially, and outside m_menuIdToKey, so its
    // check state is stored in superio_fan and not in the view_menu map.
    ID_SUPERIO_FAN = wxID_HIGHEST + 910,
};

class MainFrame : public wxFrame
{
public:
    explicit MainFrame(const wxString& title, const AppConfig& cfg);
    ~MainFrame() override;

    // Create the window layout (called on Windows after Show).
    void RealizeUI();

private:
    // Timer callback - reads metrics and refreshes graph panels.
    void OnTimer(wxTimerEvent& evt);

    // Close handler - saves window position/size to registry before closing.
    void OnClose(wxCloseEvent& evt);

    // File -> Exit handler. Needed because window-manager close requests are
    // not always delivered (WSLg/msrdc caption buttons can stop responding).
    void OnExitMenu(wxCommandEvent& evt);

    // File -> HTTP server toggle (checkable). Starts/stops the web dashboard
    // on the configured port and persists the choice in loadgraph.cfg.
    void OnHttpToggle(wxCommandEvent& evt);

    // Size handler.
    void OnSize(wxSizeEvent& evt);

    // Re-apply the system color scheme to all controls (light/dark switch).
    void ApplyTheme();

    // Register a label for theme recoloring (primary = title color).
    void AddThemedText(wxStaticText* st, bool primary);

    // Build the CPU/RAM block: row with CPU Load + RAM Usage, CPU Power row,
    // and CPU Temp / CPU Fan rows omitted entirely when both sensors report N/A.
    void BuildCpuSection(wxBoxSizer* container, wxWindow* parent);

    // Build GPU section (dynamic per-GPU: load/temp row, vram/fan row, power row).
    void BuildGpuSection(wxBoxSizer* container, wxWindow* parent);

    // Build the LLM section: a title, an info line (server kind/port, model,
    // ctx, slots) and one Tokens/s chart. Servers appearing later only change
    // the text and the points - the layout stays stable, like the CPU Fan row
    // that also fills in when its sensor starts reporting.
    void BuildLlmSection(wxBoxSizer* container, wxWindow* parent);

    // Build the total power row (CPU + all GPUs) at the bottom of the window.
    void BuildTotalPowerRow(wxBoxSizer* container, wxWindow* parent);

    // Monitoring handled via metrics_api (shared with HTTP server).

    // Timer for periodic GUI updates (1000 ms).
    wxTimer     m_timer;

    // Content panel (CPU / RAM / GPU sections).
    wxPanel*    m_content = nullptr;

    // Static header area (title bar inside the frame).
    wxWindow*   m_header = nullptr;

    // Labels that must be recolored when the system theme changes.
    std::vector<wxStaticText*> m_primaryTexts;
    std::vector<wxStaticText*> m_secondaryTexts;

    // ---- CPU / RAM row (always present) ----
    GraphPanel* m_cpuLoadGraph  = nullptr;
    GraphPanel* m_ramUsageGraph = nullptr;

    // ---- CPU sensor panels ----
    GraphPanel* m_cpuTempGraph  = nullptr;
    GraphPanel* m_cpuFanGraph   = nullptr;
    // Effective CPU frequency (MHz). Always created, like the Load chart: the
    // counter needs two ticks to produce a value, so at build time there is
    // none, and an empty chart reading "--" tells the truth until then.
    GraphPanel* m_cpuFreqGraph  = nullptr;

    // Sizer of the CPU RAM row (the slot a GPU VRAM chart occupies). Kept
    // because the fan chart can appear later: a sensor may start reporting
    // only after the UI was built (Super I/O probe, LibreHardwareMonitor
    // started afterwards), and the row is then extended in place, like the
    // web dashboard shows its Fan cell.
    wxBoxSizer* m_cpuFanRow = nullptr;

    // ---- CPU power row (watts) ----
    GraphPanel* m_cpuPowerGraph = nullptr;

    // ---- Total CPU + GPU power row (watts, above the LLM section) ----
    GraphPanel* m_totalPowerGraph = nullptr;

    // ---- Uptime label ----
    wxStaticText* m_uptimeText = nullptr;

    // ---- LLM section (local inference servers) ----
    GraphPanel*   m_llmTokGraph  = nullptr;   // summed generated tokens/s
    GraphPanel*   m_llmGpuGraph  = nullptr;   // summed LLM-process GPU %
    wxStaticText* m_llmInfoText  = nullptr;   // one line per detected server
    // Last text applied to m_llmInfoText; the label is only rewritten when
    // the text actually changes, so a steady state costs no UI work.
    wxString      m_llmInfoShown;
    // Unwrapped source text (one logical line per server) and the panel
    // width it was wrapped at; either changing forces a re-wrap.
    wxString      m_llmInfoRaw;
    int           m_llmInfoWidth = -1;

    // ---- GPU panels ----
    struct GpuPanelData
    {
        wxString    name;
        GraphPanel* loadGraph  = nullptr;
        GraphPanel* tempGraph  = nullptr;
        GraphPanel* vramGraph  = nullptr;
        GraphPanel* fanGraph   = nullptr;
        // Core and VRAM clock (MHz), the row between VRAM|Fan and Power. Both
        // are created only for cards whose driver reports the clock, so either
        // can stay null while the other does not.
        GraphPanel* freqGraph     = nullptr;
        GraphPanel* memFreqGraph  = nullptr;
        GraphPanel* powerGraph = nullptr;
        // Unit the fan panel was created with. Drivers may start or stop
        // reporting RPM later, but a panel must not change its scale and unit
        // under the user, so the choice is fixed when the panel is built.
        bool          fanInPercent = false;
    };
    std::vector<GpuPanelData> m_gpuPanels;

    // Static boxes of the GPU sections. Recolored in ApplyTheme() so the GPU
    // names match the rest of the labels (wxStaticBox uses the system color).
    std::vector<wxWindow*> m_gpuBoxes;

    // Labels that must keep a custom config color even after theme switches.
    struct ColoredLabel { wxWindow* win = nullptr; wxColour color; };
    std::vector<ColoredLabel> m_customColoredLabels;

    // View menu state persistence. Keys map to graph panel pointers so the
    // toggle handler can show/hide a specific chart on demand.
    std::map<std::string, GraphPanel*> m_viewToggles;
    // The same toggle mechanism for the non-chart items (the LLM statistics
    // text block is a wxStaticText, not a GraphPanel): the key is stored in the
    // identical view_menu map, only the window type differs.
    std::map<std::string, wxWindow*>   m_viewTextToggles;
    std::map<int, std::string>         m_menuIdToKey;

    // The View menu itself plus the check items created for it (id -> item).
    // wxMenu owns the items and the frame owns the menu bar, so the pointers
    // stay valid for the whole frame lifetime; they let the toggle handler
    // read the states and the run-time insert find its reference entry
    // without walking every menu position.
    wxMenu*                  m_viewMenu = nullptr;
    std::map<int, wxMenuItem*> m_viewItems;

    // Unified GPU category toggles: one checkbox hides/shows this metric type
    // across ALL GPUs simultaneously (e.g. "gpu_load" controls every GPU's
    // load graph). Populated during BuildGpuSection().
    struct GpuGroupToggle
    {
        std::string key;
        std::vector<GraphPanel*> panels;
    };
    std::vector<GpuGroupToggle> m_gpuGroupToggles;

    void BuildViewMenu(wxMenuBar* menuBar,
                       const std::map<std::string, bool>& initialState);
    void OnViewToggle(wxCommandEvent& evt);

    // Allocates the next id for a View check item. A dedicated counter (not
    // m_menuIdToKey.size()) keeps ids unique even when items are added at run
    // time or a key is registered twice.
    int NextViewMenuId() { return ++m_lastViewMenuId; }
    int m_lastViewMenuId = wxID_HIGHEST + 100;

    // View -> CPU fan via Super I/O (Windows only). The probe reads the
    // motherboard monitor chip through direct port access, so the first time it
    // is switched on the user confirms the notice; the confirmation is remembered
    // in loadgraph.cfg (superio_warn_ok) and never asked again.
    void OnSuperIoFanToggle(wxCommandEvent& evt);
    void ApplyHeightAdjustment(const std::string& key, bool showingItem);

    // Re-fits the window height and its minimum after a part of the UI changed
    // size on its own - an LLM chart appearing once a server starts reporting
    // a rate, or the statistics block wrapping into more lines. The View menu
    // path (ApplyHeightAdjustment) is not involved there, and without this the
    // sizer is left with less space than its children need: it then squeezes
    // the newest rows to zero height, so the bottom graphs disappear while the
    // caption is still a normal size.
    void SyncHeightToContent();

    // Average of the Tokens/s samples in which at least one server generated
    // (idle samples are excluded), shown by the strip header
    // ("Tokens/s 46.9 avg 46.9"). The window is measured in generating samples,
    // one per timer tick, so kLlmTokWindowSamples entries are five minutes of
    // generation; it slides sample by sample, and an idle period neither adds
    // nor drops anything, which keeps the last working average on the header
    // across a pause. Kept here instead of re-walking the 60-point chart buffer,
    // which drops old samples on purpose.
    std::deque<double> m_llmTokWin;
    static constexpr size_t kLlmTokWindowSamples = 300;

    // Adds the CPU fan chart to the CPU Temp row when the fan sensor starts
    // reporting data: it can appear only after the UI was built, and the web
    // dashboard already shows its Fan cell as soon as fan_rpm > 0.
    void EnsureCpuFanPanel(int fanRpm);

    // Inserts one checkbox into the View menu right after the entry named by
    // afterKey. Needed for panels that are created at run time, because the
    // menu is built once from the panels that exist at startup.
    void AddViewToggleItem(const std::string& key, const wxString& label,
                           const std::string& afterKey);

    // UI created flag (Linux: deferred to first timer tick).
    bool    m_uiCreated = false;

    // App config with chart colors.
    AppConfig m_cfg;

    // Section bounding boxes for frame drawing (m_content coordinates).
    struct SectionBox { wxString title; wxRect rect; };
    std::vector<SectionBox> m_sectionBoxes;

    void RefreshSectionBoxes();
    void OnContentPaint(wxPaintEvent& evt);

    wxDECLARE_EVENT_TABLE();
};

#endif // MAIN_FRAME_H
