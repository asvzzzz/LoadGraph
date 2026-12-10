#include "main_frame.h"
#include "theme.h"
#include "power_table.h"
#include "logger.h"
#include "metrics_api.h"
#include "storage_monitor.h"
#include "app_config.h"
#include "jsonl_log.h"
#include "app_signals.h"
#include "http_server.h"
#include <wx/display.h>
#include <wx/dcbuffer.h>
#include <wx/graphics.h>
#include <wx/dcgraph.h>
#include <wx/msgdlg.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

wxBEGIN_EVENT_TABLE(MainFrame, wxFrame)
    EVT_TIMER(wxID_ANY, MainFrame::OnTimer)
    EVT_CLOSE(MainFrame::OnClose)
    EVT_SIZE(MainFrame::OnSize)
    EVT_MENU(wxID_EXIT, MainFrame::OnExitMenu)
    EVT_MENU(ID_HTTP_TOGGLE, MainFrame::OnHttpToggle)
    EVT_MENU(ID_SUPERIO_FAN, MainFrame::OnSuperIoFanToggle)
wxEND_EVENT_TABLE()

// Parse a 6-char hex color string (e.g. "76B900") into wxColour.
static wxColour HexColor(const std::string& hex)
{
    unsigned int val = 0;
    if (hex.size() == 6 && std::sscanf(hex.c_str(), "%06x", &val) == 1)
        return wxColour(val >> 16 & 0xFF, val >> 8 & 0xFF, val & 0xFF);
    return wxColour(128, 128, 128); // fallback gray
}

static const double kAlarmTempC  = 80.0;
static const int    kGraphHeightPx = 40;

// Token count in the vendor's notation: 1k = 1024 tokens, so "512k" means the
// same 524288 window the server's own monitor screen shows. Shared by the GUI
// line; the TTY and the dashboard use the same shape.
static wxString FormatTokensK(int n)
{
	if (n < 0)    return wxString("?");
	if (n < 1024) return wxString::Format("%d", n);
	return wxString::Format("%dk", (n + 512) / 1024);
}

// Format uptime in ms as "YY:MM:DD HH:MI:SS", omitting leading zero groups.
// Short uptimes (< 1 min) render as "<N> s" to avoid bare numbers like "05".
static wxString FormatUptime(uint64_t totalMs)
{
	uint64_t s = totalMs / 1000ULL;
	const uint64_t secPerYear  = 365ULL * 24ULL * 3600ULL;
	const uint64_t secPerMonth = 30ULL * 24ULL * 3600ULL;
	const uint64_t secPerDay   = 24ULL * 3600ULL;

	uint64_t yy = s / secPerYear;  s %= secPerYear;
	uint64_t mm = s / secPerMonth; s %= secPerMonth;
	uint64_t dd = s / secPerDay;   s %= secPerDay;
	uint64_t hh = s / 3600ULL;     s %= 3600ULL;
	uint64_t mi = s / 60ULL;       s %= 60ULL;
	uint64_t ss = s;

	// Fast path: sub-minute uptimes render with an explicit unit.
	if (yy == 0 && mm == 0 && dd == 0 && hh == 0 && mi == 0)
		return wxString::Format("%llu s", static_cast<unsigned long long>(ss));

	// Format as "YY:MM:DD HH:MI:SS", skipping only leading zero groups.
	// Once a non-zero group is emitted, all remaining groups are shown too
	// (including trailing zeros such as SS=00). If everything is zero the
	// full six-field string is returned.
	bool started = false;
	wxString result;

	auto appendField = [&](uint64_t val, const wchar_t* sep) {
		if (!started && val == 0) return;
		if (!result.IsEmpty()) result += sep;
		started = true;
		result += wxString::Format("%02llu", static_cast<unsigned long long>(val));
	};

	appendField(yy, L":");
	appendField(mm, L":");
	appendField(dd, L":");

	// The date group and the time group are separated by a space, fields
	// inside a group by a colon. The separator must be chosen when the first
	// time field is written: at the point where the old code looked for a
	// trailing ':' the string ended with a digit, so the space was never
	// emitted and uptimes above one day read "1:02:03:04:05:06".
	const bool hasDate = started;
	appendField(hh, hasDate ? L" " : L":");
	appendField(mi, L":");
	appendField(ss, L":");

	if (result.IsEmpty()) return "00:00:00 00:00:00";
	return result;
}

// Convert bytes to gigabytes.
static double BytesToGbs(uint64_t bytes)
{
	return static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
}

// Validate a restored window rectangle against the connected displays. The
// saved geometry comes from loadgraph.cfg and may have been written by another
// machine or edited by hand; a window that overlaps no display at all cannot be
// reached or dragged back, so such a rectangle is rejected. wxDisplay needs an
// initialized wxApp, which is the case here (the frame is built from OnInit).
static bool IsRectOnScreen(int x, int y, int w, int h)
{
	const size_t count = wxDisplay::GetCount();
	if (count == 0) return true;   // no display information: keep saved values

	const int rw = (w > 0) ? w : 1;
	const int rh = (h > 0) ? h : 1;
	for (size_t i = 0; i < count; ++i)
	{
		const wxRect r = wxDisplay(i).GetClientArea();
		// Plain rectangle intersection: one visible pixel is enough, the user
		// can then move the window back into view.
		if (x < r.x + r.width && x + rw > r.x &&
			y < r.y + r.height && y + rh > r.y)
			return true;
	}
	return false;
}

MainFrame::MainFrame(const wxString& title, const AppConfig& cfg)
	: wxFrame(nullptr, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, wxDEFAULT_FRAME_STYLE),
	  m_cfg(cfg)
{
	// Refresh the system palette once before first use.
	Theme::Update();

	int x = m_cfg.window_x;
	int y = m_cfg.window_y;
	int w = m_cfg.window_w;
	int h = m_cfg.window_h;
	// (0,0,0,0 means "let OS decide" - default placement).
	bool hasPos = (x != 0 || y != 0);
	// The saved rectangle may come from another machine or from a hand-edited
	// config: a window placed entirely outside every connected display cannot
	// be reached or moved back, so such a position is discarded. The size is
	// clamped to the virtual desktop for the same reason.
	if (hasPos && !IsRectOnScreen(x, y, w, h))
	{
		LOGI("Saved window geometry (%d,%d %dx%d) is off screen, using default placement",
			 x, y, w, h);
		hasPos = false;
	}
	if (!hasPos) { x = 100; y = 100; w = 640; h = 720; }

	wxPoint pos = hasPos ? wxPoint(x, y) : wxDefaultPosition;
	wxSize  size = hasPos ? wxSize(w, h) : wxSize(640, 720);

	SetPosition(pos);
	SetClientSize(size);
	SetMinSize(wxSize(480, 540));

	// Icon is set in OnInit via MakeEmbeddedGreenIcon() which loads from the
	// embedded ICO bytes - avoids Win32 LoadIcon quirks.
	// Initialize the shared metrics system (CPU / RAM / GPU monitors).
	MetricsInit();

	// Log every detected GPU - helps to spot devices missing from NVML.
	const auto gpus0 = MetricsGetGpus();
	LOGI("GPU list: %d device(s)", static_cast<int>(gpus0.size()));
	for (size_t i = 0; i < gpus0.size(); ++i)
		LOGI("  GPU %d: %s", static_cast<int>(i), gpus0[i].name.c_str());

	// Build the layout first - the View menu needs the created graph panels.
	RealizeUI();

	const std::map<std::string, bool>& initialState = m_cfg.view_menu;

	wxMenuBar* menuBar = new wxMenuBar();

	// File menu first: it carries the only in-app way to quit. A window manager
	// close request is not guaranteed to arrive (under WSLg the caption is drawn
	// by msrdc and its buttons can stop reacting), so "Exit" plus Ctrl+Q must
	// exist on both platforms.
	wxMenu* fileMenu = new wxMenu();
	// Checkable toggle for the web dashboard (http://localhost:<port>).
	// Initial state mirrors what the startup config did in main.cpp.
	wxMenuItem* httpItem = fileMenu->AppendCheckItem(
		ID_HTTP_TOGGLE,
		wxString::Format("HTTP server (port %d)\tCtrl+H", m_cfg.http_port));
	httpItem->Check(IsHttpServerRunning());
	fileMenu->AppendSeparator();
	fileMenu->Append(wxID_EXIT, "Exit\tCtrl+Q");
	menuBar->Append(fileMenu, "&File");

	BuildViewMenu(menuBar, initialState);
	SetMenuBar(menuBar);

	// Remember the saved client size BEFORE applying visibility adjustments,
	// because ApplyHeightAdjustment changes the window height and we must not
	// let that override the user's persisted size on restart.
	const wxSize savedCs = GetClientSize();

	// Apply the persisted visibility (hide everything unchecked).
	for (const auto& kv : initialState)
	{
		if (!kv.second) ApplyHeightAdjustment(kv.first, false);
	}

	// Fit the window height exactly to the content - no empty space at the
	// bottom. The width stays at least the saved / minimal one.
	wxSizer* sizer = GetSizer();
	if (sizer)
	{
		const wxPoint winPos = GetPosition();
		const wxSize  mn = sizer->CalcMin();
		// Use the pre-adjustment size so user-persisted dimensions are preserved
		// even when some sections were hidden in a previous session.
		const wxSize cs = savedCs;
		// Use saved height if it is larger than content minimum - this preserves
		// the user's preferred window size across restarts.
		wxSize finalSz(std::max(cs.x, mn.x), std::max(cs.y, mn.y));

		// Do not exceed the working area of the display hosting the window
		// (with many GPUs the content can be taller than the screen).
		const int dispIdx = wxDisplay::GetFromPoint(winPos);
		int maxH = 0;
		if (dispIdx != wxNOT_FOUND)
		{
			maxH = wxDisplay(dispIdx).GetClientArea().height - 80;
			if (maxH > 0 && finalSz.y > maxH) finalSz.y = maxH;
		}
		LOGI("fit: contentMin=%dx%d before=%dx%d final=%dx%d dispIdx=%d maxH=%d",
		     mn.x, mn.y, cs.x, cs.y, finalSz.x, finalSz.y, dispIdx, maxH);

		SetClientSize(finalSz);
		Layout();
		SetPosition(winPos);

		// Prevent the window from being shrunk below the content minimum.
		// The minimum must be the OUTER window size, so the frame decorations
		// (title bar, borders, menu bar) are added to the client minimum:
		// otherwise the client area is clipped by that amount at the minimum
		// size and the bottom section disappears when the user drags the
		// resize border down to the limit.
		const wxSize deco = GetSize() - GetClientSize();
		SetMinSize(wxSize(std::max(480, mn.x + deco.x),
		                  std::max(540, mn.y + deco.y)));
	}

	RefreshSectionBoxes();

	// Log the final layout for diagnostics.
	int cw = 0, ch = 0;
	GetClientSize(&cw, &ch);
	LOGI("UI ready: gpuPanels=%d gpuKeys=%d viewKeys=%d client=%dx%d",
	     static_cast<int>(m_gpuPanels.size()),
	     static_cast<int>(m_gpuGroupToggles.size()),
	     static_cast<int>(m_viewToggles.size()), cw, ch);

	m_timer.SetOwner(this);
	// wxTimer::Start returns false when no timer could be allocated; without a
	// running timer the window would simply stay at its placeholder values, so
	// report it instead of failing silently.
	if (!m_timer.Start(1000))
		LOGE("Cannot start the 1 s update timer - the graphs stay empty");

}

MainFrame::~MainFrame()
{
	if (m_timer.IsRunning()) m_timer.Stop();

	// Detach the content paint handler before the frame is destroyed so no
	// event can reach a partially destroyed sink.
	if (m_content)
		m_content->Disconnect(wxEVT_PAINT,
		                      wxPaintEventHandler(MainFrame::OnContentPaint),
		                      nullptr, this);
}

void MainFrame::RealizeUI()
{
	if (m_uiCreated) return;

	wxBoxSizer* mainS = new wxBoxSizer(wxVERTICAL);

	// Header bar: title on the left, uptime on the right.
	m_header = new wxPanel(this, wxID_ANY);
	wxBoxSizer* hdrS = new wxBoxSizer(wxHORIZONTAL);

	// Header matches the web dashboard h1, which contains ONLY the CPU model
	// name in cyan (cpu_name config color) - no "LoadGraph" prefix. The CPU
	// label stretches and ellipsizes so the uptime never gets pushed out.
	wxString cpuLabel;
	CpuData cpuInit{};
	MetricsGetCpu(cpuInit);
#ifdef PLATFORM_WINDOWS
	const std::wstring& cpuNameW = cpuInit.cpuName;
	if (!cpuNameW.empty()) cpuLabel = wxString(cpuNameW.c_str());
	else                   cpuLabel = "(N/A)";
#else
	const std::string& cpuNameS = cpuInit.cpuName;
	if (!cpuNameS.empty()) cpuLabel = wxString::FromUTF8(cpuNameS.c_str());
	else                   cpuLabel = "(N/A)";
#endif
	// Consolas to match the dashboard font (Consolas, monospace).
	const wxFont cpuFont(MakeUiFont(15, true));

	wxStaticText* cpuT = new wxStaticText(m_header, wxID_ANY, cpuLabel);
	cpuT->SetFont(cpuFont);
	// Reserve space for the uptime label so it is never clipped at minimum
	// width. The CPU label ellipsizes instead of pushing uptime off-screen.
	const int kUptimeMinWidth = 200;
	cpuT->SetMaxSize(wxSize(-1, -1));
	// CPU name keeps its config color across theme switches.
	m_customColoredLabels.push_back({ cpuT, HexColor(m_cfg.cpu_name_color) });
	hdrS->Add(cpuT, 1, wxALL | wxALIGN_CENTER_VERTICAL, 6);

	m_uptimeText = new wxStaticText(m_header, wxID_ANY, " Uptime: ...");
	AddThemedText(m_uptimeText, false);
	// Give uptime a minimum width so it is never compressed to nothing.
	m_uptimeText->SetMinSize(wxSize(kUptimeMinWidth, -1));
	hdrS->Add(m_uptimeText, 0, wxALL | wxALIGN_CENTER_VERTICAL, 6);

	m_header->SetSizer(hdrS);
	mainS->Add(m_header, 0, wxEXPAND);

	// Content: CPU section, GPU section, total power row.
	m_content = new wxPanel(this, wxID_ANY);

	// The section borders are painted on m_content: its coordinate space
	// matches the child windows exactly (no title bar offset), and the border
	// lines fall into the background gaps where no child window covers them.
	m_content->SetBackgroundStyle(wxBG_STYLE_PAINT);
	m_content->Connect(wxEVT_PAINT,
	                   wxPaintEventHandler(MainFrame::OnContentPaint),
	                   nullptr, this);

	wxBoxSizer* contentS = new wxBoxSizer(wxVERTICAL);

	// Guaranteed background gaps: the outer border lines (6 px) and the shared
	// line between two sections (5 px) are painted on m_content, so they must
	// land in areas that are not covered by child windows.
	contentS->AddSpacer(6);

	BuildCpuSection(contentS, m_content);
	contentS->AddSpacer(5);
	if (MetricsGpuAvailable()) BuildGpuSection(contentS, m_content);
	// Total Power sits above the LLM section: the power sum stays next to the
	// hardware rows it is derived from, and the LLM statistics are the last
	// thing in the window.  The 5 px gap between the two sections is added
	// here (Total Power has no trailing spacer of its own), and only when the
	// LLM section exists - otherwise the bottom gap would grow to 11 px.
	BuildTotalPowerRow(contentS, m_content);
	if (MetricsLlmEnabled())
	{
		contentS->AddSpacer(5);
		BuildLlmSection(contentS, m_content);
	}
	contentS->AddSpacer(6);

	m_content->SetSizer(contentS);
	mainS->Add(m_content, 1, wxEXPAND);

	SetSizer(mainS);
	ApplyTheme();

	// Force an initial layout pass so the header is correctly sized even when
	// the frame starts at minimum dimensions (prevents uptime text from being
	// clipped before the first timer tick triggers a resize).
	Layout();

	m_uiCreated = true;
}

void MainFrame::BuildCpuSection(wxBoxSizer* container, wxWindow* parent)
{
	// The CPU rows mirror the GPU section row by row: Load + Temp first,
	// then RAM + Fan (RAM takes the slot a GPU VRAM chart occupies), then
	// Power across the full width, so both sections read the same way.

	// Row 1: CPU Load + CPU Temp.
	wxBoxSizer* row1 = new wxBoxSizer(wxHORIZONTAL);

	m_cpuLoadGraph = new GraphPanel(parent, "Load", "%");
	m_cpuLoadGraph->SetYRange(0.0, 100.0);
	m_cpuLoadGraph->SetYMode(GraphYMode::Percent);
	m_cpuLoadGraph->SetColor(HexColor(m_cfg.cpu_load_color));
	m_cpuLoadGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));
	row1->Add(m_cpuLoadGraph, 1, wxEXPAND | wxLEFT | wxRIGHT, 5);
	m_viewToggles["cpu_load"] = m_cpuLoadGraph;

	CpuData cpuInit{};
	MetricsGetCpu(cpuInit);

	if (cpuInit.temperature >= 0.0)
	{
		m_cpuTempGraph = new GraphPanel(parent, "Temp", "C");
		m_cpuTempGraph->SetYRange(0.0, 100.0);
		m_cpuTempGraph->SetYMode(GraphYMode::Celsius);
		m_cpuTempGraph->SetAlarmThreshold(kAlarmTempC);
		m_cpuTempGraph->SetColor(HexColor(m_cfg.cpu_temp_color));
		m_cpuTempGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));
		row1->Add(m_cpuTempGraph, 1, wxEXPAND | wxLEFT | wxRIGHT, 5);
		m_viewToggles["cpu_temp"] = m_cpuTempGraph;
	}

	// No vertical padding: rows share vertical space proportionally so all
	// graphs scale together when the window is resized.
	container->Add(row1, 1, wxEXPAND);
	container->AddSpacer(5);

	// Row 2: RAM Usage (+ CPU Fan when a fan sensor exists).
	wxBoxSizer* row2 = new wxBoxSizer(wxHORIZONTAL);
	// Remembered so EnsureCpuFanPanel() can extend this row later.
	m_cpuFanRow = row2;

	m_ramUsageGraph = new GraphPanel(parent, "RAM", "GB");
	m_ramUsageGraph->SetYMode(GraphYMode::Gigabytes);
	m_ramUsageGraph->SetColor(HexColor(m_cfg.ram_color));
	m_ramUsageGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));
	// Fixed 0..total RAM range: avoids a drifting auto-scale.
	RamData ramInit{};
	MetricsGetRam(ramInit);
	if (ramInit.totalBytes > 0)
		m_ramUsageGraph->SetYRange(0.0, std::ceil(BytesToGbs(ramInit.totalBytes)));
	row2->Add(m_ramUsageGraph, (cpuInit.fanRpm > 0) ? 1 : 2,
	          wxEXPAND | wxLEFT | wxRIGHT, 5);
	m_viewToggles["ram"] = m_ramUsageGraph;

	if (cpuInit.fanRpm > 0)
	{
		m_cpuFanGraph = new GraphPanel(parent, "Fan", "RPM");
		// Same scale and colour as a GPU fan chart in RPM mode, and the
		// web dashboard uses the configured fan colour for this chart too.
		m_cpuFanGraph->SetYRange(0.0, 3000.0);
		m_cpuFanGraph->SetColor(HexColor(m_cfg.gpu_fan_color));
		m_cpuFanGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));
		row2->Add(m_cpuFanGraph, 1, wxEXPAND | wxLEFT | wxRIGHT, 5);
		m_viewToggles["fan"] = m_cpuFanGraph;
	}

	container->Add(row2, 1, wxEXPAND);
	container->AddSpacer(5);

	// Row 2b: CPU Freq (MHz), full width. Always created, like the Load chart:
	// the performance counter needs two ticks to produce a value, so at build
	// time there is none, and an empty chart reading "--" tells the truth until
	// then. Auto-scaled: the clock moves over the whole range of the silicon
	// and a fixed range would clip turbo or flatten idle.
	wxBoxSizer* rowFreq = new wxBoxSizer(wxHORIZONTAL);
	m_cpuFreqGraph = new GraphPanel(parent, "Freq", "MHz");
	m_cpuFreqGraph->SetColor(HexColor(m_cfg.cpu_freq_color));
	m_cpuFreqGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));
	rowFreq->Add(m_cpuFreqGraph, 1, wxEXPAND | wxLEFT | wxRIGHT, 5);
	m_viewToggles["cpu_freq"] = m_cpuFreqGraph;
	container->Add(rowFreq, 1, wxEXPAND);
	container->AddSpacer(5);

	// Row 3: CPU Power (only when a TDP or a real power sensor is known).
	if (cpuInit.tdpWatts > 0.0)
	{
		m_cpuPowerGraph = new GraphPanel(parent, "Power", "W");
		const double maxP = std::max(250.0, cpuInit.tdpWatts * 1.1);
		m_cpuPowerGraph->SetYRange(0.0, maxP);
		m_cpuPowerGraph->SetYMode(GraphYMode::Watts);
		m_cpuPowerGraph->SetColor(HexColor(m_cfg.cpu_power_color));
		m_cpuPowerGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));

		// No trailing spacer here: RealizeUI adds the 5 px gap between the
		// CPU section and the next one, so their border lines coincide.
		container->Add(m_cpuPowerGraph, 1, wxEXPAND | wxLEFT | wxRIGHT, 5);

		m_viewToggles["cpu_power"] = m_cpuPowerGraph;
	}
}

void MainFrame::BuildGpuSection(wxBoxSizer* container, wxWindow* parent)
{
	const std::vector<GpuData> gpus = MetricsGetGpus();
	if (gpus.empty()) return;

	// Seven group toggles: one checkbox controls this metric type on ALL GPUs.
	static const char* kGroupKeys[7] = {
		"gpu_load", "gpu_temp", "gpu_vram", "gpu_fan",
		"gpu_freq", "gpu_memfreq", "gpu_power"
	};
	for (int k = 0; k < 7; ++k)
	{
		const bool exists = std::any_of(
			m_gpuGroupToggles.begin(), m_gpuGroupToggles.end(),
			[k](const GpuGroupToggle& g) { return g.key == kGroupKeys[k]; });
		if (!exists)
		{
			GpuGroupToggle gt;
			gt.key = kGroupKeys[k];
			m_gpuGroupToggles.push_back(gt);
		}
	}

	// Register a panel in its GPU metric-type group.
	auto addPanel = [this](const char* key, GraphPanel* panel)
	{
		for (GpuGroupToggle& g : m_gpuGroupToggles)
		{
			if (g.key == key) { g.panels.push_back(panel); break; }
		}
	};

	for (size_t i = 0; i < gpus.size(); ++i)
	{
		const GpuData& gpu = gpus[i];

		// "GPU N: <model> (CUDA<idx>)" - the CUDA suffix matches the device
		// numbering LM Studio / llama.cpp uses; omitted when the card is not
		// a CUDA device or the driver did not expose the order.
		wxString gpuTitle = wxString::Format("GPU %d: ", static_cast<int>(i))
			+ wxString::FromUTF8(gpu.name.c_str());
		if (gpu.cudaIndex >= 0)
			gpuTitle += wxString::Format(" (CUDA%d)", gpu.cudaIndex);

		// Title label as a direct child of the container (proportion=0, no stretch).
		wxStaticText* gpuTitleLabel = new wxStaticText(parent, wxID_ANY, gpuTitle);
		// 13 px bold Consolas, like the dashboard .gpu-title rule.
		gpuTitleLabel->SetFont(MakeUiFont(13, true));
		gpuTitleLabel->SetBackgroundColour(HexColor(m_cfg.section_bg_color));
		gpuTitleLabel->SetForegroundColour(HexColor(m_cfg.gpu_name_color));
		m_customColoredLabels.push_back({ gpuTitleLabel, HexColor(m_cfg.gpu_name_color) });
		m_gpuBoxes.push_back(gpuTitleLabel);
		container->Add(gpuTitleLabel, 0, wxLEFT | wxRIGHT, 5);

		GpuPanelData data;
		data.name = wxString::FromUTF8(gpu.name.c_str());

		// Row 1: Load + Temp.
		wxBoxSizer* row1 = new wxBoxSizer(wxHORIZONTAL);
		// The Load chart is created even when the first sample carries no value.
		// For Intel (IGCL engine stats, i915/xe PMU) and partly for AMD the
		// utilization is the delta of two counter reads, so the first sample of
		// every run is legitimately N/A (-1); the second one is not. The rows of
		// a GPU section are fixed when the UI is built, and creating a panel
		// later would mean restructuring those sizers, while an empty chart that
		// reads "--" tells the truth: no measurement yet.
		data.loadGraph = new GraphPanel(parent, "Load", "%");
		data.loadGraph->SetYMode(GraphYMode::Percent);
		// Fixed 0..100% range: auto scaling showed -1..2 at idle.
		data.loadGraph->SetYRange(0.0, 100.0);
		data.loadGraph->SetColor(HexColor(m_cfg.gpu_load_color));
		data.loadGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));
		row1->Add(data.loadGraph, 1, wxEXPAND | wxLEFT | wxRIGHT, 5);
		addPanel("gpu_load", data.loadGraph);
		if (gpu.temperature >= 0.0)
		{
			data.tempGraph = new GraphPanel(parent, "Temp", "C");
			data.tempGraph->SetYMode(GraphYMode::Celsius);
			// Fixed 0..100 C range: predictable scale instead of a drifting one.
			data.tempGraph->SetYRange(0.0, 100.0);
			data.tempGraph->SetAlarmThreshold(kAlarmTempC);
			data.tempGraph->SetColor(HexColor(m_cfg.gpu_temp_color));
			data.tempGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));
			row1->Add(data.tempGraph, 1, wxEXPAND | wxLEFT | wxRIGHT, 5);
			addPanel("gpu_temp", data.tempGraph);
		}
		if (row1->GetItemCount() > 0)
		{
			container->Add(row1, 1, wxEXPAND);
			container->AddSpacer(5);
		}
		else
		{
			// Nothing to show in this row: a sizer that is never added to a
			// parent has no owner, so release it here instead of leaking it.
			delete row1;
		}

		// Row 2: VRAM + Fan.
		wxBoxSizer* row2 = new wxBoxSizer(wxHORIZONTAL);
		if (gpu.vramTotalBytes > 0)
		{
			data.vramGraph = new GraphPanel(parent, "VRAM", "GB");
			data.vramGraph->SetYMode(GraphYMode::Gigabytes);
			// Fixed 0..total VRAM range (auto scaling showed -1..2 at idle).
			data.vramGraph->SetYRange(0.0, std::ceil(BytesToGbs(gpu.vramTotalBytes)));
			data.vramGraph->SetColor(HexColor(m_cfg.gpu_vram_color));
			data.vramGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));
			row2->Add(data.vramGraph, (gpu.fanPercent >= 0.0 || gpu.fanRpm >= 0) ? 1 : 2,
			          wxEXPAND | wxLEFT | wxRIGHT, 5);
			addPanel("gpu_vram", data.vramGraph);
		}
		if (gpu.fanPercent >= 0.0 || gpu.fanRpm >= 0)
		{
			// RPM is preferred because the CPU fan chart is in RPM too; the
			// percentage is only used when the driver never reports RPM.
			const bool inPercent = !(gpu.fanRpm >= 0);
			data.fanInPercent = inPercent;
			data.fanGraph = new GraphPanel(parent, "Fan", inPercent ? "%" : "RPM");
			// Fixed range: 0..100% for a percentage panel. For RPM the scale is
			// the fan maximum reported by the card rounded up to 500 RPM, and
			// the shared 0..3000 scale when the driver gives no maximum (NVIDIA
			// NVML and NVAPI have no RPM limit at all).
			const double rpmMax = (gpu.fanMaxRpm > 0)
				? std::ceil(static_cast<double>(gpu.fanMaxRpm) / 500.0) * 500.0
				: 3000.0;
			data.fanGraph->SetYRange(0.0, inPercent ? 100.0 : rpmMax);
			data.fanGraph->SetColor(HexColor(m_cfg.gpu_fan_color));
			data.fanGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));
			row2->Add(data.fanGraph, (gpu.vramTotalBytes > 0) ? 1 : 2,
			          wxEXPAND | wxLEFT | wxRIGHT, 5);
			addPanel("gpu_fan", data.fanGraph);
		}
		if (row2->GetItemCount() > 0)
		{
			container->Add(row2, 1, wxEXPAND);
			container->AddSpacer(5);
		}
		else
		{
			// Same as row1: an orphan sizer would never be deleted.
			delete row2;
		}

		// Row 2b: Freq + Mem Freq - the core and the VRAM clock in MHz, the
		// two numbers that say whether a card is working, waiting for the bus
		// or capped. Created only for cards whose driver reports the clock,
		// like Temp and Fan: a chart that can never receive a point would sit
		// there reading "--" for the whole run. The Y scale is fixed to the
		// card's maximum clock when the driver reports one (NVIDIA via
		// nvmlDeviceGetMaxClockInfo, Intel Linux via gt_max_freq_mhz), so an
		// idle flatline sits near the bottom and a boost spike is read against
		// the full range of the silicon - the same pattern as the fan chart
		// using iMaxRPM. Where no maximum exists the chart auto-scales as
		// before rather than inventing a range.
		wxBoxSizer* rowFreq = new wxBoxSizer(wxHORIZONTAL);
		if (gpu.gpuFreqMhz >= 0.0)
		{
			data.freqGraph = new GraphPanel(parent, "Freq", "MHz");
			data.freqGraph->SetColor(HexColor(m_cfg.gpu_freq_color));
			data.freqGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));
			if (gpu.gpuFreqMaxMhz > 0.0)
				data.freqGraph->SetYRange(0.0, gpu.gpuFreqMaxMhz * 1.1);
			rowFreq->Add(data.freqGraph, (gpu.vramFreqMhz >= 0.0) ? 1 : 2,
			          wxEXPAND | wxLEFT | wxRIGHT, 5);
			addPanel("gpu_freq", data.freqGraph);
		}
		if (gpu.vramFreqMhz >= 0.0)
		{
			data.memFreqGraph = new GraphPanel(parent, "Mem Freq", "MHz");
			data.memFreqGraph->SetColor(HexColor(m_cfg.gpu_memfreq_color));
			data.memFreqGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));
			if (gpu.vramFreqMaxMhz > 0.0)
				data.memFreqGraph->SetYRange(0.0, gpu.vramFreqMaxMhz * 1.1);
			rowFreq->Add(data.memFreqGraph, (gpu.gpuFreqMhz >= 0.0) ? 1 : 2,
			          wxEXPAND | wxLEFT | wxRIGHT, 5);
			addPanel("gpu_memfreq", data.memFreqGraph);
		}
		if (rowFreq->GetItemCount() > 0)
		{
			container->Add(rowFreq, 1, wxEXPAND);
			container->AddSpacer(5);
		}
		else
		{
			// Same as row1 and row2: an orphan sizer would never be deleted.
			delete rowFreq;
		}

		// Row 3: Power (rounded up to the next multiple of 50 W).
		if (gpu.powerWatts >= 0.0 || gpu.powerLimitWatts > 0.0)
		{
			data.powerGraph = new GraphPanel(parent, "Power", "W");
			data.powerGraph->SetYMode(GraphYMode::Watts);
			data.powerGraph->SetColor(HexColor(m_cfg.gpu_power_color));
			data.powerGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));

			double limit = gpu.powerLimitWatts;
			if (limit <= 0.0) limit = static_cast<double>(PowerTable::GetGpuTdp(gpu.name));
			if (limit <= 0.0) limit = 400.0;
			data.powerGraph->SetYRange(0.0, std::max(250.0, limit * 1.1));

			container->Add(data.powerGraph, 1, wxEXPAND | wxLEFT | wxRIGHT, 5);
			addPanel("gpu_power", data.powerGraph);
		}

		m_gpuPanels.push_back(data);

		// Background gap after each GPU section so its bottom border line is
		// not covered by the next section's first child window. When the last
		// row already added a spacer, the gap is exactly 5 px already.
		if (container->GetItemCount() > 0)
		{
			wxSizerItem* last = container->GetItem(container->GetItemCount() - 1);
			if (!(last && last->IsSpacer()))
				container->AddSpacer(5);
		}
	}
}

// Greedy word wrap of one logical LLM info line into physical lines that
// fit availW pixels (measured with the label's own font). A word longer
// than the width stays alone on its line - text is never silently
// dropped, the window just has to be wide enough for it.
static void WrapLlmLine(const wxString& line, wxClientDC& dc, int availW,
                        wxArrayString& out)
{
	size_t pos = 0;
	while (pos < line.Len())
	{
		size_t cut = pos;
		size_t probe = pos;
		while (probe < line.Len())
		{
			size_t sp = line.find(' ', probe);
			if (sp == wxString::npos) sp = line.Len();
			if (cut == pos || dc.GetTextExtent(line.Mid(pos, sp - pos)).x <= availW)
			{
				cut = sp;
				probe = (sp < line.Len()) ? sp + 1 : sp;
			}
			else break;
		}
		out.Add(line.Mid(pos, cut - pos));
		pos = cut;
		while (pos < line.Len() && line[pos] == ' ') ++pos;
	}
	if (out.empty()) out.Add(wxString());
}

void MainFrame::BuildLlmSection(wxBoxSizer* container, wxWindow* parent)
{
	// Section header, same look as a GPU title strip but in the LLM color.
	wxStaticText* llmTitle = new wxStaticText(parent, wxID_ANY, "LLM");
	llmTitle->SetFont(MakeUiFont(13, true));
	llmTitle->SetBackgroundColour(HexColor(m_cfg.section_bg_color));
	llmTitle->SetForegroundColour(HexColor(m_cfg.llm_color));
	m_customColoredLabels.push_back({ llmTitle, HexColor(m_cfg.llm_color) });
	container->Add(llmTitle, 0, wxLEFT | wxRIGHT, 5);
	container->AddSpacer(2);

	// Multi-line status text, one row per detected server. Rewritten only when
	// its content changes (see OnTimer), so an idle state costs no repaints.
	m_llmInfoText = new wxStaticText(parent, wxID_ANY, "");
	m_llmInfoText->SetFont(MakeUiFont(12));
	m_llmInfoText->SetBackgroundColour(HexColor(m_cfg.section_bg_color));
	m_llmInfoText->SetForegroundColour(HexColor(m_cfg.cpu_name_color));
	container->Add(m_llmInfoText, 0, wxLEFT | wxRIGHT, 5);
	container->AddSpacer(3);

	// One chart for the summed generated tokens/s across all servers (usually
	// there is only one). Auto Y scale so any model speed fills it sensibly.
	// No unit suffix: the title "Tokens/s" already carries it (the web label
	// reads the same way), and one decimal matches the web's "61.3".
	m_llmTokGraph = new GraphPanel(parent, "Tokens/s", "");
	m_llmTokGraph->SetYMode(GraphYMode::TokPerSec);
	m_llmTokGraph->SetColor(HexColor(m_cfg.llm_color));
	m_llmTokGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));
	container->Add(m_llmTokGraph, 1, wxEXPAND | wxLEFT | wxRIGHT, 5);

	m_llmTokGraph->Hide();   // shown by OnTimer once a server reports a rate

	// Second chart: how hard the server processes hit the GPU, summed over
	// the detected servers. For products that never expose tokens/s
	// (Strata, Ollama, LM Studio) this is the LLM activity signal.
	m_llmGpuGraph = new GraphPanel(parent, "LLM GPU", "%");
	m_llmGpuGraph->SetYRange(0.0, 100.0);
	m_llmGpuGraph->SetYMode(GraphYMode::Percent);
	m_llmGpuGraph->SetColor(HexColor(m_cfg.gpu_load_color));
	m_llmGpuGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));
	container->Add(m_llmGpuGraph, 1, wxEXPAND | wxLEFT | wxRIGHT, 5);

	m_llmGpuGraph->Hide();   // shown by OnTimer once a server reports GPU %

	// Three View checkboxes cover this section: "llm_text" toggles the
	// per-server statistics block, "llm" and "llm_gpu" the two charts. The
	// section header stays in every combination (it is a plain title).
	m_viewTextToggles["llm_text"] = m_llmInfoText;
	m_viewToggles["llm"]     = m_llmTokGraph;
	m_viewToggles["llm_gpu"] = m_llmGpuGraph;

	// No trailing spacer: this section is the last one in the window now, so
	// its bottom border line lives in the caller's 6 px bottom gap.  A spacer
	// here would stack on top of that gap and make the bottom 11 px.
}

void MainFrame::BuildTotalPowerRow(wxBoxSizer* container, wxWindow* parent)
{
	// Fixed 0..1000 W range.
	m_totalPowerGraph = new GraphPanel(parent, "Total Power", "W");
	m_totalPowerGraph->SetYRange(0.0, 1000.0);
	m_totalPowerGraph->SetYMode(GraphYMode::Watts);
	m_totalPowerGraph->SetColor(HexColor(m_cfg.total_power_color));
	m_totalPowerGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));
	container->Add(m_totalPowerGraph, 1, wxEXPAND | wxLEFT | wxRIGHT, 5);

	m_viewToggles["Total Power"] = m_totalPowerGraph;
}

void MainFrame::BuildViewMenu(wxMenuBar* menuBar, const std::map<std::string, bool>& initialState)
{
	wxMenu* vm = new wxMenu();
	// Remembered for AddViewToggleItem()/OnViewToggle(): the run-time insert and
	// the state persistence need the menu without searching for its title.
	m_viewMenu = vm;

	auto addToggle = [&](const char* key, const wxString& label)
	{
		const int id = NextViewMenuId();
		m_menuIdToKey[id] = key;

		bool checked = true;
		const auto itS = initialState.find(key);
		if (itS != initialState.end()) checked = itS->second;

		wxMenuItem* mi = vm->AppendCheckItem(id, label);
		if (!mi) return;
		m_viewItems[id] = mi;
		mi->Check(checked);

		Bind(wxEVT_MENU, &MainFrame::OnViewToggle, this, id);
	};

	if (m_viewToggles.count("cpu_load"))  addToggle("cpu_load",  "CPU Load");
	if (m_viewToggles.count("ram"))       addToggle("ram",       "System RAM");
	if (m_viewToggles.count("cpu_power")) addToggle("cpu_power", "CPU Power");
	if (m_viewToggles.count("cpu_temp"))  addToggle("cpu_temp",  "CPU Temp");
	if (m_viewToggles.count("cpu_freq"))  addToggle("cpu_freq",  "CPU Freq");
	if (m_viewToggles.count("fan"))       addToggle("fan",       "CPU Fan");

	const bool anyGpu = !m_gpuGroupToggles.empty();
	if (anyGpu)
	{
		vm->AppendSeparator();
		addToggle("gpu_load",  "GPU Load");
		addToggle("gpu_temp",  "GPU Temp");
		addToggle("gpu_vram",  "GPU VRAM");
		addToggle("gpu_fan",   "GPU Fan");
		addToggle("gpu_freq",  "GPU Freq");
		addToggle("gpu_memfreq", "GPU Mem Freq");
		addToggle("gpu_power", "GPU Power");
	}

	if (m_viewTextToggles.count("llm_text") || m_viewToggles.count("llm") ||
	    m_viewToggles.count("llm_gpu") || m_viewToggles.count("Total Power"))
	{
		vm->AppendSeparator();
		if (m_viewTextToggles.count("llm_text"))
			addToggle("llm_text", "LLM Statistics");
		if (m_viewToggles.count("llm"))
			addToggle("llm", "LLM Tokens/s");
		if (m_viewToggles.count("llm_gpu"))
			addToggle("llm_gpu", "LLM GPU %");
		if (m_viewToggles.count("Total Power"))
			addToggle("Total Power", "Total Power");
	}

#ifdef PLATFORM_WINDOWS
	// Windows only: on Linux the CPU fan comes from /sys/class/hwmon and needs
	// no switch at all. The Super I/O probe writes to the LPC config port of an
	// otherwise unknown chip, so it stays off until it is asked for here or in
	// loadgraph.cfg. The check state is not part of m_menuIdToKey, so
	// OnViewToggle() does not write it into the view_menu map.
	vm->AppendSeparator();
	wxMenuItem* siProbe = vm->AppendCheckItem(ID_SUPERIO_FAN, "CPU Fan via Super I/O");
	if (siProbe) siProbe->Check(m_cfg.superio_fan);
#endif

	menuBar->Append(vm, "&View");
}

void MainFrame::OnViewToggle(wxCommandEvent& evt)
{
	const auto itK = m_menuIdToKey.find(evt.GetId());
	if (itK == m_menuIdToKey.end()) return;

	// Show/hide the panels and resize the window by exactly one row.
	ApplyHeightAdjustment(itK->second, evt.IsChecked());

	// The statistics block is word-wrapped to the panel width and pinned to a
	// measured pixel size: drop that cache when the block is toggled so the
	// next timer tick re-measures and re-wraps it for the current width.
	if (itK->second == "llm_text")
	{
		m_llmInfoRaw.Clear();
		m_llmInfoShown.Clear();
		m_llmInfoWidth = -1;
	}

	// Persist the checked state of every toggle. The items are read through the
	// pointers saved when they were created: walking all menus by position and
	// matching the "&View" title would break as soon as the toolkit reorders
	// items inserted at run time.
	std::map<std::string, bool> state;
	bool foundAny = false;
	for (const auto& kv : m_viewItems)
	{
		if (!kv.second) continue;
		const auto itId = m_menuIdToKey.find(kv.first);
		if (itId == m_menuIdToKey.end()) continue;
		state[itId->second] = kv.second->IsChecked();
		foundAny = true;
	}
	if (foundAny)
	{
		m_cfg.view_menu = state;
		SaveAppConfig(m_cfg);
	}
}

void MainFrame::OnSuperIoFanToggle(wxCommandEvent& evt)
{
	const bool want = evt.IsChecked();

	if (want && !m_cfg.superio_warn_ok)
	{
		// Asked once, the answer is stored in loadgraph.cfg (superio_warn_ok).
		const int answer = wxMessageBox(
			"Reading the CPU fan from the motherboard monitor chip needs direct "
			"I/O port access.\n\n"
			"LoadGraph reads only the tachometer registers of a Nuvoton NCT679x "
			"and clears that chip's monitor I/O space lock - the same access "
			"LibreHardwareMonitor performs - and never touches fan control. A "
			"config port write to a chip that is not recognized can still have "
			"side effects on uncommon hardware.\n\n"
			"Enable the probe? This notice is shown only once.",
			"Super I/O fan probe",
			wxYES_NO | wxNO_DEFAULT | wxICON_WARNING, this);
		if (answer != wxYES)
		{
			// Put the check mark back and leave the config untouched.
			wxMenuBar* mbDecline = GetMenuBar();
			if (mbDecline)
			{
				wxMenuItem* mi = mbDecline->FindItem(ID_SUPERIO_FAN);
				if (mi) mi->Check(false);
			}
			LOGI("Super I/O fan probe declined by the user.");
			return;
		}
		m_cfg.superio_warn_ok = true;
	}

	m_cfg.superio_fan = want;
	// The polling thread applies the request on its next tick and identifies
	// the chip again; turning it off reports the fan as N/A when the probe was
	// the only source, so the chart does not keep a frozen value.
	MetricsSetSuperIoFanProbe(want);
	SaveAppConfig(m_cfg);

	wxMenuBar* mb = GetMenuBar();
	if (mb)
	{
		wxMenuItem* mi = mb->FindItem(ID_SUPERIO_FAN);
		if (mi) mi->Check(want);
	}
	LOGI("Super I/O fan probe %s from the View menu.", want ? "enabled" : "disabled");
}

void MainFrame::ApplyHeightAdjustment(const std::string& key, bool showingItem)
{
	wxSizer* sizer = GetSizer();
	if (!sizer) return;

	// 1. Find the windows controlled by this menu key: a GPU category (several
	//    panels at once), one chart, or a text item. They are collected as
	//    wxWindow* because showing/hiding is all that happens here, and the LLM
	//    statistics block is a wxStaticText, not a GraphPanel.
	std::vector<wxWindow*> wins;
	const auto itG = std::find_if(
		m_gpuGroupToggles.begin(), m_gpuGroupToggles.end(),
		[&key](const GpuGroupToggle& g) { return g.key == key; });
	if (itG != m_gpuGroupToggles.end())
	{
		for (GraphPanel* p : itG->panels) wins.push_back(p);
	}
	else
	{
		const auto itV = m_viewToggles.find(key);
		if (itV != m_viewToggles.end() && itV->second) wins.push_back(itV->second);
		const auto itT = m_viewTextToggles.find(key);
		if (itT != m_viewTextToggles.end() && itT->second) wins.push_back(itT->second);
	}
	if (wins.empty()) return;

	// 2. Minimal content height before the change.
	const wxPoint pos = GetPosition();
	const int oldMinH = sizer->CalcMin().y;

	// 3. Toggle visibility: a hidden window is ignored by CalcMin(), so the
	//    content height changes by roughly the row minimum (kGraphHeightPx).
	for (wxWindow* w : wins)
	{
		if (w) w->Show(showingItem);
	}

	const wxSize mn2 = sizer->CalcMin();
	const int newMinH = mn2.y;
	const wxSize cs = GetClientSize();
	int newH = cs.y - (oldMinH - newMinH);
	if (newH < newMinH) newH = newMinH;

	// 4. Keep the outer minimum in sync with the new content minimum so the
	//    window can be shrunk exactly to the visible content: no clipping of
	//    the bottom graph and no empty space left at the bottom.
	const wxSize deco = GetSize() - GetClientSize();
	SetMinSize(wxSize(std::max(480, mn2.x + deco.x),
	                  std::max(540, mn2.y + deco.y)));

	// 5. Resize without moving the window position.
	SetClientSize(cs.x, newH);
	Layout();
	SetPosition(pos);
	RefreshSectionBoxes();
	Refresh();
	if (m_content) m_content->Refresh();
}

void MainFrame::SyncHeightToContent()
{
	wxSizer* sizer = GetSizer();
	if (!sizer) return;

	// A hidden window, a shorter label or a new row all change the sizer's
	// minimum; until the cached best sizes are dropped, CalcMin() keeps
	// reporting the old geometry.
	if (m_content) m_content->InvalidateBestSize();
	InvalidateBestSize();

	const wxPoint pos = GetPosition();
	const wxSize  cs  = GetClientSize();
	const wxSize  mn  = sizer->CalcMin();

	// Never shrink the window here (the user may have made it taller on
	// purpose), only make it tall enough for the content. The same display
	// work-area cap the startup fit uses applies, so a taller window is not
	// pushed off the screen.
	int newH = std::max(cs.y, mn.y);
	const int dispIdx = wxDisplay::GetFromPoint(pos);
	if (dispIdx != wxNOT_FOUND)
	{
		const int maxH = wxDisplay(dispIdx).GetClientArea().height - 80;
		if (maxH > 0 && newH > maxH) newH = maxH;
	}

	// The minimum has to follow the content too, otherwise a stale one keeps
	// the window smaller than the rows need - the deficit is exactly what
	// collapses them. It is capped by the reachable height (newH) for the same
	// reason: a minimum that cannot be reached would make the deficit
	// permanent.
	const wxSize deco = GetSize() - GetClientSize();
	SetMinSize(wxSize(std::max(480, mn.x + deco.x),
	                  std::max(540, std::min(mn.y, newH) + deco.y)));

	if (newH != cs.y) SetClientSize(cs.x, newH);
	Layout();
	SetPosition(pos);
	RefreshSectionBoxes();
	Refresh();
	if (m_content) m_content->Refresh();
}

void MainFrame::EnsureCpuFanPanel(int fanRpm)
{
	if (m_cpuFanGraph || fanRpm <= 0) return;
	if (!m_cpuFanRow || !m_ramUsageGraph || !m_content) return;

	m_cpuFanGraph = new GraphPanel(m_content, "Fan", "RPM");
	// Same scale and colour the build path gives a fan chart, so a panel that
	// appears later is not drawn differently from one created at startup.
	m_cpuFanGraph->SetYRange(0.0, 3000.0);
	m_cpuFanGraph->SetColor(HexColor(m_cfg.gpu_fan_color));
	m_cpuFanGraph->SetBgColor(HexColor(m_cfg.chart_bg_color));
	// Seed the chart with the value that triggered the row so the first paint
	// is not an empty panel.
	m_cpuFanGraph->AddPoint(static_cast<double>(fanRpm));

	// The RAM panel was given proportion 2 while it was alone in the row;
	// both panels share the row now.
	wxSizerItem* ramItem = m_cpuFanRow->GetItem(m_ramUsageGraph);
	if (ramItem) ramItem->SetProportion(1);
	m_cpuFanRow->Add(m_cpuFanGraph, 1, wxEXPAND | wxLEFT | wxRIGHT, 5);
	m_viewToggles["fan"] = m_cpuFanGraph;

	// Honour the saved View menu choice; no entry means the row is visible.
	const auto itS = m_cfg.view_menu.find("fan");
	m_cpuFanGraph->Show(itS == m_cfg.view_menu.end() ? true : itS->second);

	AddViewToggleItem("fan", "CPU Fan", "cpu_temp");

	// No window resize: the row already existed, only its horizontal split
	// changes, and the minimum height of the content is unchanged.
	m_content->InvalidateBestSize();
	if (m_content->GetSizer()) m_content->GetSizer()->Layout();
	Layout();
	m_content->Refresh();
	LOGI("CPU fan sensor reported %d RPM, Fan chart added to the CPU row.", fanRpm);
}

void MainFrame::AddViewToggleItem(const std::string& key, const wxString& label,
                                  const std::string& afterKey)
{
	// The View menu created in BuildViewMenu(); no menu bar rebuild happens
	// later, so the saved pointer is the menu the item belongs to.
	wxMenu* vm = m_viewMenu;
	if (!vm) return;

	// Insert right after the reference entry. Its menu item pointer was saved
	// when the entry was created; this wxWidgets build has no wxMenu lookup by
	// item, so the position of that exact pointer is found by comparing the
	// menu's own items. When the reference is gone the item goes to the end.
	size_t pos = vm->GetMenuItemCount();
	for (const auto& kv : m_menuIdToKey)
	{
		if (kv.second != afterKey) continue;
		const auto itItem = m_viewItems.find(kv.first);
		if (itItem == m_viewItems.end() || !itItem->second) break;
		for (size_t i = 0; i < vm->GetMenuItemCount(); ++i)
		{
			if (vm->FindItemByPosition(i) == itItem->second)
			{
				pos = i + 1;
				break;
			}
		}
		break;
	}

	const int id = NextViewMenuId();
	m_menuIdToKey[id] = key;

	wxMenuItem* mi = vm->InsertCheckItem(pos, id, label);
	if (!mi) return;
	m_viewItems[id] = mi;
	const auto itS = m_cfg.view_menu.find(key);
	mi->Check(itS == m_cfg.view_menu.end() ? true : itS->second);
	Bind(wxEVT_MENU, &MainFrame::OnViewToggle, this, id);
}

void MainFrame::OnTimer(wxTimerEvent&)
{
	// A shutdown signal (Ctrl+C, pkill, terminal or WSL session closed) closes
	// the window through the normal path instead of terminating the process, so
	// the config save and the sensor thread joins still happen. The delay is
	// bounded by the 1000 ms timer interval.
	const int sig = PollShutdownSignal();
	if (sig != 0)
	{
		LOGI("Shutdown signal %d received, closing window.", sig);
		Close();
		return;
	}

	if (!m_uiCreated) return;

	CpuData  cpu{};
	MetricsGetCpu(cpu);
	RamData  ram{};
	MetricsGetRam(ram);
	const std::vector<GpuData> gpus = MetricsGetGpus();

	// JSONL snapshot log (self-throttled to 5 s, no-op when disabled).
	JsonlLogSnapshot(cpu, ram, gpus);

	// React to live light/dark theme switches.
	if (Theme::Update()) ApplyTheme();

	// Uptime label.
	if (m_uptimeText && cpu.uptimeMs > 0)
		m_uptimeText->SetLabel(" Uptime: " + FormatUptime(cpu.uptimeMs));

	// CPU / RAM graphs.
	if (m_cpuLoadGraph && cpu.loadPercent >= 0.0)
		m_cpuLoadGraph->AddPoint(cpu.loadPercent);
	if (m_ramUsageGraph && ram.totalBytes > 0)
	{
		// Guard against an unsigned underflow if the counters are inconsistent.
		const uint64_t usedBytes = (ram.freeBytes < ram.totalBytes)
			? (ram.totalBytes - ram.freeBytes) : 0;
		m_ramUsageGraph->AddPoint(BytesToGbs(usedBytes));
	}

	// CPU sensors. The fan panel is created on the fly the first time the
	// sensor reports data, so a late sensor also gets a chart here.
	EnsureCpuFanPanel(cpu.fanRpm);
	if (m_cpuTempGraph && cpu.temperature >= 0.0)
		m_cpuTempGraph->AddPoint(cpu.temperature);
	if (m_cpuFanGraph && cpu.fanRpm > 0)
		m_cpuFanGraph->AddPoint(static_cast<double>(cpu.fanRpm));
	if (m_cpuFreqGraph && cpu.freqMhz >= 0.0)
		m_cpuFreqGraph->AddPoint(cpu.freqMhz);

	// GPU graphs + total power accumulator.
	double totalWatts = (cpu.powerWatts > 0.0) ? cpu.powerWatts : 0.0;
	if (ram.powerWatts > 0.0) totalWatts += ram.powerWatts;

	const size_t n = std::min(gpus.size(), m_gpuPanels.size());
	for (size_t i = 0; i < n; ++i)
	{
		const GpuData& gpu = gpus[i];
		GpuPanelData& d = m_gpuPanels[i];

		if (d.loadGraph && gpu.loadPercent >= 0.0) d.loadGraph->AddPoint(gpu.loadPercent);
		if (d.tempGraph && gpu.temperature >= 0.0) d.tempGraph->AddPoint(gpu.temperature);
		if (d.vramGraph && gpu.vramTotalBytes > 0)
			d.vramGraph->AddPoint(BytesToGbs(gpu.vramUsedBytes));
		if (d.fanGraph)
		{
			// The unit is fixed when the panel is created, so a chart never
			// mixes RPM and percentage points if a driver starts reporting
			// both later.
			if (d.fanInPercent)
			{
				if (gpu.fanPercent >= 0.0)
					d.fanGraph->AddPoint(gpu.fanPercent);
			}
			else if (gpu.fanRpm >= 0)
				d.fanGraph->AddPoint(static_cast<double>(gpu.fanRpm));
		}
		if (d.freqGraph && gpu.gpuFreqMhz >= 0.0) d.freqGraph->AddPoint(gpu.gpuFreqMhz);
		if (d.memFreqGraph && gpu.vramFreqMhz >= 0.0) d.memFreqGraph->AddPoint(gpu.vramFreqMhz);
		if (d.powerGraph && gpu.powerWatts >= 0.0) d.powerGraph->AddPoint(gpu.powerWatts);

		if (gpu.powerWatts > 0.0) totalWatts += gpu.powerWatts;
	}

	// Add storage power.
	auto storage = MetricsGetStorage();
	for (const auto& s : storage)
	{
		if (s.powerWatts > 0.0) totalWatts += s.powerWatts;
	}

	// LLM servers: rebuild the info line (only when the text actually
	// changed) and feed the summed generated tokens/s into the chart. The
	// chart appears the first time any server reports a rate and stays,
	// tracking idle (0 t/s) afterwards.
	if (m_llmInfoText)
	{
		const std::vector<LlmData> llms = MetricsGetLlm();
		double sumGen = 0.0;
		bool   anyRate = false;
		// LLM GPU chart: merge the servers' per-adapter totals and read the
		// busiest adapter, so the value stays on the 0..100 scale the chart
		// is built for (a flat per-row sum showed 280% on a 3-adapter host
		// when two servers worked on different GPUs).
		std::map<std::string, double> gpuAd;
		double flatGpu = -1.0;   // fallback for sources without per-adapter data
		wxString info;
		for (const auto& l : llms)
		{
			if (l.genTokPerSec >= 0.0) { sumGen += l.genTokPerSec; anyRate = true; }
			if (!l.gpuByAdapter.empty())
			{
				for (const auto& a : l.gpuByAdapter) gpuAd[a.first] += a.second;
			}
			// The row itself reads this number, so the chart must never sit
			// below it: a server whose per-adapter map arrived empty (attribution
			// not resolved yet, or a source that has none) still has a value to
			// plot. The fallback keeps the maximum of the rows rather than their
			// sum, which is what kept the panel inside its 0..100 scale.
			if (l.gpuPct >= 0.0)
			{
				if (flatGpu < 0.0) flatGpu = 0.0;
				if (l.gpuPct > flatGpu) flatGpu = l.gpuPct;
			}
			if (!info.empty()) info += "\n";
			info += wxString::FromUTF8(l.kind.c_str())
			      + wxString::Format(" @%d", l.port);
			// A server that publishes a loaded-model count and says "none" is
			// describing a stopped engine: Unsloth Studio keeps its UI port open
			// after unloading (its /props then reports only the endpoint map,
			// /metrics answers 503), LM Studio does the same when no model is
			// loaded. Naming that state beats an empty cell.
			const bool noModel = ((l.kind == "unsloth" || l.kind == "lmstudio") &&
			                      l.modelCount == 0);
			// An Unsloth server's throughput is served by its engine, so with no
			// engine there is nothing to add about the rate - "model unloaded"
			// already says why. LM Studio has no rate API loaded model or not, so
			// its "tps not exposed" hint stays.
			const bool rateExplained = (l.kind == "unsloth" && l.modelCount == 0);
			if (!l.model.empty())
				info += " | " + wxString::FromUTF8(l.model.c_str());
			else if (noModel)
				info += " | model unloaded";
			if (l.modelCount > 1)
				info += wxString::Format(" +%d more", l.modelCount - 1);
			if (l.nCtx >= 0)
			{
				// Fill first, size second, like the Strata monitor: the number
				// that matters is how much of the window is busy, not the limit.
				// No percent - it is the quotient of the two printed numbers,
				// and the compact "used/total" shape is what the user reads off.
				// Concatenated rather than printf("%s", wxString): the wide and
				// narrow builds of wx disagree on what %s expects.
				if (l.ctxUsed >= 0)
					info += " | ctx " + FormatTokensK(l.ctxUsed) +
					        "/" + FormatTokensK(l.nCtx);
				else
					info += " | ctx " + FormatTokensK(l.nCtx);
			}
			if (l.slotsTotal >= 0)
			{
				// LM Studio names the slot count (its config.parallel) but not
				// how many of them are busy, so the busy side prints as "?"
				// instead of a made-up 0.
				info += " | slots ";
				if (l.slotsBusy >= 0) info += wxString::Format("%d", l.slotsBusy);
				else                  info += "?";
				info += wxString::Format("/%d", l.slotsTotal);
			}
			// Generated rate first, then the prompt rate: the same order and
			// the same wording the web card uses, so a user reading both
			// surfaces sees the same pair of numbers. "gen" is only printed
			// when the server exposes a rate; a server without one is already
			// described by the prompt branch below ("tps not exposed"). A rate
			// of 0 while a request is running is reported as "measuring":
			// llama.cpp and Strata publish throughput when a completion
			// closes, so 0 at that moment means "not yet measured".
			if (l.genTokPerSec >= 0.0)
			{
				// The average comes from the monitor, over this server's own
				// generating samples inside a sliding window (5 min): one
				// accumulator per surface would make the GUI, the TTY and the
				// dashboard drift apart, and an average over the whole process
				// lifetime describes the models of the past, not the one that
				// is loaded now.
				// "gen <current>, avg <mean of this server's recent active
				// readings> t/s" - printed from the second sample of the window
				// on, so a single sample is not passed off as a trend.
				const bool measuring = (l.genTokPerSec == 0.0 && l.generating);
				const bool hasAvg    = (l.avgSamples >= 2 && l.avgTokPerSec >= 0.0);
				wxString seg = " | gen";
				if (measuring) seg += " measuring";
				else           seg += wxString::Format(" %.1f", l.genTokPerSec);
				if (hasAvg)    seg += wxString::Format(", avg %.1f", l.avgTokPerSec);
				// The unit belongs at the end of the pair, and is left out of
				// a bare "measuring" (there is no number to attach it to).
				if (!measuring || hasAvg) seg += " t/s";
				info += seg;
			}
			if (l.promptTokPerSec > 0.0)
				info += wxString::Format(" | prompt %.0f t/s", l.promptTokPerSec);
			else if (l.promptTokPerSec >= 0.0)
				info += " | prompt idle";
			else if (l.kind != "llama-server" && !rateExplained)
				info += " | tps not exposed";
			if (l.gpuPct >= 0.0)
				info += wxString::Format(" | GPU %.0f%%", l.gpuPct);
			if (l.vramBytes >= 0)
				info += wxString::Format(" | VRAM %.1f GB",
					static_cast<double>(l.vramBytes) / (1024.0 * 1024.0 * 1024.0));
		}
		double sumGpu = flatGpu;
		for (const auto& a : gpuAd)
			if (a.second > sumGpu) sumGpu = a.second;
		const bool anyGpu = (sumGpu >= 0.0);
		if (info.empty())
			info = "no local servers detected";

		// Long server lines are word-wrapped to the current panel width:
		// a plain static label clips whatever exceeds its box, and the
		// sizer keeps the PREVIOUS text's geometry unless the label is
		// pinned to a measured pixel size (multi-line labels are not
		// re-measured automatically on every platform).
		const int parentW = m_llmInfoText->GetParent()
		                    ? m_llmInfoText->GetParent()->GetClientSize().GetWidth()
		                    : 0;
		const int availW  = parentW - 10;   // wxLEFT|wxRIGHT border=5 each side
		// A hidden statistics block is neither measured nor rewritten: the
		// word wrap needs a device context and a layout pass, which is wasted
		// work while the user has it switched off in the View menu.
		if (m_llmInfoText->IsShown() &&
		    (info != m_llmInfoRaw || availW != m_llmInfoWidth))
		{
			wxClientDC dc(m_llmInfoText);
			dc.SetFont(m_llmInfoText->GetFont());
			wxString shown;
			int lines = 0, maxW = 0;
			size_t p0 = 0;
			while (p0 <= info.Len())
			{
				const size_t nl = info.find('\n', p0);
				wxString logical = info.Mid(
					p0, nl == wxString::npos ? wxString::npos : nl - p0);
				logical.Trim(false);
				wxArrayString phys;
				WrapLlmLine(logical, dc, availW > 40 ? availW : 40, phys);
				for (const wxString& ph : phys)
				{
					if (lines > 0) shown += "\n";
					shown += ph;
					++lines;
					maxW = wxMax(maxW, dc.GetTextExtent(ph).x);
				}
				if (nl == wxString::npos) break;
				p0 = nl + 1;
			}
			if (shown != m_llmInfoShown)
			{
				m_llmInfoShown = shown;
				m_llmInfoText->SetLabel(shown);
				const wxSize bsz(maxW + 2,
				                 lines * dc.GetCharHeight() + 2);
				m_llmInfoText->SetMinSize(bsz);
				m_llmInfoText->SetMaxSize(bsz);
				// The wrapped label is taller than before: the content needs
				// more space, and the window (and its minimum) has to follow.
				SyncHeightToContent();
			}
			m_llmInfoRaw   = info;
			m_llmInfoWidth = availW;
		}
		if (m_llmTokGraph)
		{
			if (anyRate)
			{
				// The label's average counts only the samples in which some
				// server generated - the same rule as the per-server averages in
				// the rows - and the window is measured in those samples, so it
				// covers the last five minutes of generation and slides one
				// sample at a time. The plotted curve keeps the idle samples
				// (idle has to stay visible in the strip), while the average
				// describes the speed of the generating model; a pause neither
				// adds nor removes samples, so the header keeps its last value.
				if (sumGen > 0.0)
					m_llmTokWin.push_back(sumGen);
				while (m_llmTokWin.size() > kLlmTokWindowSamples)
					m_llmTokWin.pop_front();
				if (!m_llmTokGraph->IsShown())
				{
					// Respect the View menu: show only when the user has not
					// unchecked "LLM Tokens/s".
					const auto itV = m_cfg.view_menu.find("llm");
					const bool allowed =
						(itV == m_cfg.view_menu.end()) ? true : itV->second;
					if (allowed)
					{
						m_llmTokGraph->Show();
						// A new row makes the content taller: keep the window
						// and its minimum in step so nothing gets squeezed.
						SyncHeightToContent();
					}
				}
				m_llmTokGraph->AddPoint(sumGen);
				// Same average over the same samples the strip plots, shown in
				// its header like the web label "Tokens/s 35.3 t/s avg 35.2".
				wxString tokAvg;
				if (m_llmTokWin.size() >= 2)
				{
					double winSum = 0.0;
					for (const double s : m_llmTokWin)
						winSum += s;
					tokAvg = wxString::Format("avg %.1f",
						winSum / static_cast<double>(m_llmTokWin.size()));
				}
				m_llmTokGraph->SetExtraReadout(tokAvg);
			}
			else if (m_llmTokGraph->IsShown())
			{
				// Servers exist but none reports a rate (no --metrics): the
				// chart tracks 0 so idle is visible, matching the web card.
				m_llmTokGraph->AddPoint(0.0);
				m_llmTokGraph->SetExtraReadout(wxString());
			}
		}
		if (m_llmGpuGraph)
		{
			if (anyGpu)
			{
				if (!m_llmGpuGraph->IsShown())
				{
					// Respect the View menu: show only when the user has not
					// unchecked "LLM GPU %".
					const auto itV = m_cfg.view_menu.find("llm_gpu");
					const bool allowed =
						(itV == m_cfg.view_menu.end()) ? true : itV->second;
					if (allowed)
					{
						m_llmGpuGraph->Show();
						SyncHeightToContent();
					}
				}
				// Sum over servers of the Task-Manager-style per-process
				// engine utilization; two servers sharing an adapter add up
				// just like in Task Manager, so no artificial clamp.
				m_llmGpuGraph->AddPoint(sumGpu);
			}
			else if (m_llmGpuGraph->IsShown())
			{
				// Attribution unavailable or servers gone: track idle.
				m_llmGpuGraph->AddPoint(0.0);
			}
		}
	}

	if (m_cpuPowerGraph && cpu.powerWatts > 0.0)
		m_cpuPowerGraph->AddPoint(cpu.powerWatts);
	if (m_totalPowerGraph)
		m_totalPowerGraph->AddPoint(totalWatts);

}

void MainFrame::OnClose(wxCloseEvent& evt)
{
	int x = 0, y = 0, w = 0, h = 0;
	GetPosition(&x, &y);
	GetClientSize(&w, &h);
	m_cfg.window_x = x;
	m_cfg.window_y = y;
	m_cfg.window_w = w;
	m_cfg.window_h = h;
	SaveAppConfig(m_cfg);

	if (m_timer.IsRunning()) m_timer.Stop();
	// Join the HTTP server thread before exiting: the global std::thread in
	// lib_http must not be destroyed while still joinable (std::terminate).
	LOGI("OnClose: stopping the HTTP server.");
	StopHttpServer();
	LOGI("OnClose: HTTP server stopped, shutting the sensors down.");
	MetricsShutdown();
	LOGI("OnClose: sensors shut down, closing the window.");

	evt.Skip();
}

void MainFrame::OnExitMenu(wxCommandEvent&)
{
	// Same path as the caption close button: OnClose() persists the window
	// geometry, stops the update timer and shuts the sensors down, then the
	// event loop exits because no top level window is left.
	Close();
}

void MainFrame::OnHttpToggle(wxCommandEvent&)
{
	// StopHttpServer() may block up to ~1 s (accept loop select timeout), plus
	// up to the 5 s socket I/O timeout if a client stalls mid-request -
	// acceptable for a menu click.
	if (IsHttpServerRunning())
	{
		StopHttpServer();
		m_cfg.http_enabled = false;
		LOGI("HTTP server stopped (File menu).");
	}
	else
	{
		// bind() happens synchronously inside StartHttpServer, so a port
		// conflict is known right here and the check state stays honest.
		m_cfg.http_enabled = StartHttpServer(m_cfg);
		if (m_cfg.http_enabled)
			LOGI("HTTP server started on port %d (File menu).", m_cfg.http_port);
		else
			LOGI("HTTP server failed to start on port %d (File menu).", m_cfg.http_port);
	}
	SaveAppConfig(m_cfg);

	wxMenuBar* mb = GetMenuBar();
	if (mb)
	{
		wxMenuItem* mi = mb->FindItem(ID_HTTP_TOGGLE);
		if (mi) mi->Check(m_cfg.http_enabled);
	}
}

// Recursively unite the rectangles (m_content coordinates) of all shown
// windows inside the given sizer. Nested sizers (graph rows) are traversed so
// the section bounds include every visible graph. Window positions are
// relative to m_content because every graph panel is its direct child.
static void UnionShownBounds(wxSizer* sizer, wxRect& out, bool& has)
{
	if (!sizer) return;
	const size_t n = sizer->GetItemCount();
	for (size_t i = 0; i < n; ++i)
	{
		wxSizerItem* si = sizer->GetItem(i);
		if (!si || !si->IsShown()) continue;

		if (wxWindow* w = si->GetWindow())
		{
			if (!w->IsShown()) continue;
			const wxPoint p = w->GetPosition();
			const wxSize  s = w->GetSize();
			if (s.x <= 0 || s.y <= 0) continue;
			const wxRect r(p.x, p.y, s.x, s.y);
			if (!has) { out = r; has = true; }
			else out.Union(r);
		}
		else if (wxSizer* sub = si->GetSizer())
		{
			UnionShownBounds(sub, out, has);
		}
	}
}

void MainFrame::RefreshSectionBoxes()
{
	m_sectionBoxes.clear();
	if (!m_content) return;
	wxSizer* sizer = m_content->GetSizer();
	if (!sizer) return;

	// Split the direct children of the content sizer into sections: items
	// before the first "GPU ..." label form the CPU section, every GPU label
	// starts its own section, the Total Power graph its own, and the LLM title
	// the last one (the LLM statistics sit at the very bottom of the window).
	struct Section { wxString title; std::vector<wxSizerItem*> items; };
	std::vector<Section> sections;
	Section* cur = nullptr;

	const size_t n = sizer->GetItemCount();
	for (size_t i = 0; i < n; ++i)
	{
		wxSizerItem* si = sizer->GetItem(i);
		if (!si || !si->IsShown()) continue;
		wxWindow* w = si->GetWindow();
		wxStaticText* st = w ? dynamic_cast<wxStaticText*>(w) : nullptr;
		const bool isGpuTitle = (st != nullptr) && st->GetLabel().StartsWith("GPU ");
		// The LLM header is the exact label "LLM" (info lines below it belong
		// to the section, they start with the server kind instead).
		const bool isLlmTitle = (st != nullptr) && (st->GetLabel() == "LLM");
		const bool isTotalPower = (w != nullptr) && (w == m_totalPowerGraph);

		if (isGpuTitle || isLlmTitle || isTotalPower)
		{
			Section s;
			s.title = isTotalPower ? wxString("Total Power")
			          : (isLlmTitle ? wxString("LLM") : st->GetLabel());
			sections.push_back(s);
			cur = &sections.back();
		}
		else if (!cur)
		{
			Section s;
			s.title = "CPU";
			sections.push_back(s);
			cur = &sections.back();
		}
		cur->items.push_back(si);
	}

	// Build one border rectangle per section, expanded 3 px into the
	// background gaps around it so the lines are not covered by children.
	const wxSize cc = m_content->GetClientSize();
	for (const Section& sec : sections)
	{
		wxRect r;
		bool has = false;
		for (wxSizerItem* si : sec.items)
		{
			if (!si) continue;
			if (wxWindow* w = si->GetWindow())
			{
				if (!w->IsShown()) continue;
				const wxPoint p = w->GetPosition();
				const wxSize  s = w->GetSize();
				if (s.x <= 0 || s.y <= 0) continue;
				const wxRect wr(p.x, p.y, s.x, s.y);
				if (!has) { r = wr; has = true; }
				else r.Union(wr);
			}
			else if (wxSizer* sub = si->GetSizer())
			{
				UnionShownBounds(sub, r, has);
			}
		}
		if (!has) continue;

		int x1 = r.x - 3;
		int y1 = r.y - 3;
		int x2 = r.x + r.width + 2;   // right line:  child right edge + 3
		int y2 = r.y + r.height + 2;  // bottom line: child bottom edge + 3

		// Clamp into the content client area (a long GPU title may be wider
		// than the graphs and must not push the border outside the panel).
		if (x1 < 2) x1 = 2;
		if (y1 < 0) y1 = 0;
		if (x2 > cc.x - 3) x2 = cc.x - 3;
		if (y2 > cc.y - 1) y2 = cc.y - 1;
		if (x2 < x1 || y2 < y1) continue;

		m_sectionBoxes.push_back(
			{ sec.title, wxRect(x1, y1, x2 - x1 + 1, y2 - y1 + 1) });
	}
}

void MainFrame::OnSize(wxSizeEvent& evt)
{
	evt.Skip();

	// Repaint everything that changed size: the frame clears the strips
	// vacated by shrinking children, the header and the content panel redraw
	// themselves with the new layout. The section borders are recomputed by
	// OnContentPaint itself, so no explicit call is needed here.
	Refresh();
	if (m_header) m_header->Refresh();
	if (m_content) m_content->Refresh();
}

void MainFrame::OnContentPaint(wxPaintEvent&)
{
	// The event comes from m_content, so the DC must be bound to that panel:
	// a DC created for the frame would leave the panel surface unpainted and
	// the background gaps would show the system default color instead of the
	// theme background. The panel uses wxBG_STYLE_PAINT, so we own the fill.
	wxAutoBufferedPaintDC dc(m_content);
	dc.SetBackground(wxBrush(m_content->GetBackgroundColour()));
	dc.Clear();

	// Recompute the boxes: a sizer layout may have moved the children after
	// the last RefreshSectionBoxes() call (paint runs after the size event).
	RefreshSectionBoxes();

	// Diagnostic: space between the last section card bottom and the content
	// bottom - must stay at the 6 px bottom gap at any window size.  Measured
	// from the section boxes, not from one named graph: the last section is
	// the LLM one now, and the boxes follow the layout whatever it is.
#ifdef LOADGRAPH_DEBUG
	if (!m_sectionBoxes.empty())
	{
		int lastBottom = 0;
		for (const SectionBox& sb : m_sectionBoxes)
			lastBottom = std::max(lastBottom, sb.rect.y + sb.rect.height);
		const wxSize cc = m_content->GetClientSize();
		LOGI("Paint: content=%dx%d lastBottom=%d bottomGap=%d boxes=%d",
		     cc.x, cc.y, lastBottom, cc.y - lastBottom,
		     static_cast<int>(m_sectionBoxes.size()));
	}
#endif

	// Section cards: filled rounded rectangles in the section background color,
	// matching the dashboard ".section { background:#16213e; border-radius:8px }".
	{
		wxGCDC gdc(dc);
		if (gdc.GetGraphicsContext())
		{
			gdc.SetBrush(wxBrush(HexColor(m_cfg.section_bg_color)));
			gdc.SetPen(*wxTRANSPARENT_PEN);
			for (const SectionBox& sb : m_sectionBoxes)
				gdc.DrawRoundedRectangle(sb.rect.x, sb.rect.y, sb.rect.width, sb.rect.height, 8.0);
		}
	}

	// No evt.Skip(): with wxBG_STYLE_PAINT the default handler must not run,
	// otherwise the buffered content may be overwritten by the erase logic.
}

void MainFrame::ApplyTheme()
{
	const wxColour bg      = HexColor(m_cfg.page_bg_color);
	const wxColour section = HexColor(m_cfg.section_bg_color);
	const wxColour text    = Theme::Text();
	const wxColour sub     = Theme::SubText();

	SetBackgroundColour(bg);
	if (m_header)  m_header->SetBackgroundColour(section);
	if (m_content) m_content->SetBackgroundColour(bg);

	for (wxStaticText* t : m_primaryTexts)
		if (t) t->SetForegroundColour(text);
	for (wxStaticText* t : m_secondaryTexts)
		if (t) t->SetForegroundColour(sub);

	// GPU section boxes: wxStaticBox defaults to the system color, recolor it
	// to match the graph titles.
	for (wxWindow* b : m_gpuBoxes)
	{
		if (!b) continue;
		b->SetForegroundColour(text);
		b->SetBackgroundColour(section);
		b->Refresh();
	}

	// Re-apply chart canvas / section colors for every graph panel: the panel
	// canvas uses the chart background while the title row blends into the
	// section card, exactly like the web dashboard cells.
	const wxColour chartBg = HexColor(m_cfg.chart_bg_color);
	auto stylePanel = [&](GraphPanel* p)
	{
		if (!p) return;
		p->SetBgColor(chartBg);
		p->SetSectionColor(section);
	};
	for (const auto& kv : m_viewToggles)
		stylePanel(kv.second);
	for (const GpuGroupToggle& g : m_gpuGroupToggles)
		for (GraphPanel* p : g.panels)
			stylePanel(p);

	// Re-apply custom config colors for labels that must keep them across theme switches.
	for (const auto& cl : m_customColoredLabels)
	{
		if (cl.win) cl.win->SetForegroundColour(cl.color);
	}

	Refresh();
	// The frame Refresh() does not repaint child windows: redraw the content
	// panel so the section borders follow the new background colour.
	if (m_content) m_content->Refresh();
}

void MainFrame::AddThemedText(wxStaticText* st, bool primary)
{
	if (!st) return;
	if (primary) m_primaryTexts.push_back(st);
	else         m_secondaryTexts.push_back(st);
}
