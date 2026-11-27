//
// MainPage.xaml.cpp
// Implementation of the MainPage class.
//

#include "pch.h"
#include "MainPage.xaml.h"

using namespace wp81vidplayer;

using namespace Platform;
using namespace Windows::ApplicationModel;
using namespace Windows::Foundation;
using namespace Windows::Foundation::Collections;
using namespace Windows::Storage;
using namespace Windows::System::Display;
using namespace Windows::UI::Core;
using namespace Windows::UI::ViewManagement;
using namespace Windows::UI::Xaml;
using namespace Windows::UI::Xaml::Controls;
using namespace Windows::UI::Xaml::Controls::Primitives;
using namespace Windows::UI::Xaml::Data;
using namespace Windows::UI::Xaml::Input;
using namespace Windows::UI::Xaml::Media;
using namespace Windows::UI::Xaml::Navigation;
using namespace Windows::Phone::UI::Input;
using namespace concurrency;

namespace
{
	// Removes the spaces and line breaks around a string
	String^ Trim(String^ s)
	{
		if (s == nullptr) return "";
		std::wstring w(s->Data());
		size_t first = w.find_first_not_of(L" \t\r\n");
		if (first == std::wstring::npos) return "";
		size_t last = w.find_last_not_of(L" \t\r\n");
		return ref new String(w.substr(first, last - first + 1).c_str());
	}

	String^ ToPlatformString(const char* s)
	{
		std::wstring w;
		while (*s) w += (wchar_t)(unsigned char)*s++;
		return ref new String(w.c_str());
	}
}

MainPage::MainPage() :
	_generation(0),
	_statsStart(0),
	_displayRequested(false),
	_fullScreen(false)
{
	InitializeComponent();
	memset(&_lastStats, 0, sizeof(_lastStats));

	// Hardware decoder and rendering in the SwapChainPanel, created once (the decoder is flushed between two streams)
	_engine = std::make_shared<VideoEngine>();
	if (_engine->Initialize() && _engine->AttachPanel(reinterpret_cast<IUnknown*>(VideoPanel)))
	{
		UpdatePanelSize();
	}
	else
	{
		_engineError = ref new String(L"Video not available: ") + ToPlatformString(_engine->Error());
		Debug("%s\n", _engine->Error());
		_engine.reset();
		TextBlockStatus->Text = _engineError;
	}

	_displayRequest = ref new DisplayRequest();

	_statsTimer = ref new DispatcherTimer();
	TimeSpan interval;
	interval.Duration = 10000000; // 1 s
	_statsTimer->Interval = interval;
	_statsTimer->Tick += ref new EventHandler<Object^>(this, &MainPage::StatsTimer_Tick);

	HardwareButtons::BackPressed += ref new EventHandler<BackPressedEventArgs ^>(this, &MainPage::HardwareButtons_BackPressed);
	Application::Current->Suspending += ref new SuspendingEventHandler(this, &MainPage::App_Suspending);
}

void MainPage::HardwareButtons_BackPressed(Object^ sender, Windows::Phone::UI::Input::BackPressedEventArgs^ e)
{
	if (_fullScreen)
	{
		e->Handled = true;
		SetFullScreen(false);
	}
	else if (!IsStateMain())
	{
		// Return to the main panel.
		e->Handled = true;
		StateMain();
	}
}

/// <summary>
/// Invoked when this page is about to be displayed in a Frame.
/// </summary>
void MainPage::OnNavigatedTo(NavigationEventArgs^ e)
{
	(void) e;	// Unused parameter

	// Last server used
	IPropertySet^ values = ApplicationData::Current->LocalSettings->Values;
	if (values->HasKey("host"))
	{
		TextBoxHost->Text = safe_cast<String^>(values->Lookup("host"));
	}
	if (values->HasKey("port"))
	{
		TextBoxPort->Text = safe_cast<String^>(values->Lookup("port"));
	}
}

void wp81vidplayer::Debug(const char* format, ...)
{
	va_list args;
	va_start(args, format);

	char buffer[256];
	vsnprintf_s(buffer, sizeof(buffer), _TRUNCATE, format, args);

	OutputDebugStringA(buffer);

	va_end(args);
}

void wp81vidplayer::DebugString(const wchar_t * prefix, Platform::String^ s)
{
	std::wstring line(prefix);
	if (s != nullptr) line += s->Data();
	line += L"\n";
	OutputDebugStringW(line.c_str());
}

void wp81vidplayer::MainPage::AppBarButton_Click(Platform::Object^ sender, Windows::UI::Xaml::RoutedEventArgs^ e)
{
	Button^ b = (Button^)sender;
	if (b->Tag->ToString() == "Connect")
	{
		Connect();
	}
	else if (b->Tag->ToString() == "Disconnect")
	{
		Disconnect("Disconnected");
	}
	else if (b->Tag->ToString() == "FullScreen")
	{
		SetFullScreen(true);
	}
	else if (b->Tag->ToString() == "Help")
	{
		// Want to see the help page.
		StateHelp();
	}
}

void wp81vidplayer::MainPage::Video_Tapped(Platform::Object^ sender, Windows::UI::Xaml::Input::TappedRoutedEventArgs^ e)
{
	SetFullScreen(!_fullScreen);
}

////////////////////////////////////
// Streaming

void wp81vidplayer::MainPage::Connect()
{
	String^ host = Trim(TextBoxHost->Text);
	String^ port = Trim(TextBoxPort->Text);
	int portNumber = _wtoi(port->Data());
	if (host->IsEmpty())
	{
		TextBlockStatus->Text = "Enter the address of the server.";
		return;
	}
	if (!_engine)
	{
		TextBlockStatus->Text = _engineError;
		return;
	}
	if (portNumber <= 0 || portNumber > 65535)
	{
		TextBlockStatus->Text = "Enter a port between 1 and 65535.";
		return;
	}
	TextBoxHost->Text = host;
	TextBoxPort->Text = port;

	IPropertySet^ values = ApplicationData::Current->LocalSettings->Values;
	values->Insert("host", host);
	values->Insert("port", port);

	Disconnect("");

	// The callback comes from a network thread: back to the UI thread, and ignore an old player.
	unsigned int generation = ++_generation;
	CoreDispatcher^ dispatcher = Dispatcher;
	WeakReference weakPage(this);
	StreamPlayer::StoppedCallback stopped = [dispatcher, weakPage, generation](String^ reason)
	{
		dispatcher->RunAsync(CoreDispatcherPriority::Normal, ref new DispatchedHandler([weakPage, generation, reason]()
		{
			MainPage^ page = weakPage.Resolve<MainPage>();
			if (page != nullptr) page->OnPlayerStopped(generation, reason);
		}));
	};

	memset(&_lastStats, 0, sizeof(_lastStats));
	_statsStart = GetTickCount64();
	_player = std::make_shared<StreamPlayer>(_engine, stopped);
	TextBlockStatus->Text = ref new String(L"Connecting to ") + host + L":" + port + L"...";
	TextBlockOverlay->Text = "";
	_player->Start(host, port);

	if (!_displayRequested)
	{
		_displayRequest->RequestActive(); // keep the screen on while watching
		_displayRequested = true;
	}
	_statsTimer->Start();
	UpdateAppBar();
}

void wp81vidplayer::MainPage::Disconnect(String^ status)
{
	DebugString(L"Disconnect: ", status);
	if (_player)
	{
		_player->Stop();
		_player.reset();
	}
	_generation++;
	_statsTimer->Stop();
	if (_engine) _engine->EndStream(); // black screen
	if (_displayRequested)
	{
		_displayRequest->RequestRelease();
		_displayRequested = false;
	}
	TextBlockStatus->Text = status;
	TextBlockOverlay->Text = "";
	if (_fullScreen && !status->IsEmpty()) SetFullScreen(false); // show why it stopped
	UpdateAppBar();
}

void wp81vidplayer::MainPage::OnPlayerStopped(unsigned int generation, String^ reason)
{
	if (generation != _generation) return;
	Disconnect(Trim(reason));
}

void wp81vidplayer::MainPage::StatsTimer_Tick(Platform::Object^ sender, Platform::Object^ e)
{
	if (!_player || !_engine) return;

	StreamPlayer::Stats stats = _player->GetStats();
	VideoEngine::Stats video = _engine->TakeStats();
	uint64_t now = GetTickCount64();
	double seconds = (now - _statsStart) / 1000.0;
	if (seconds <= 0) seconds = 1;
	_statsStart = now;
	unsigned int kbps = (unsigned int)((stats.bytesReceived - _lastStats.bytesReceived) * 8 / 1000 / seconds);

	Debug("in %u skip %u dec %u shown %u drop %u | %u kbit/s | decode %.1f/%.1f ms | screen %.1f/%.1f ms | gap %d ms | ka %u/%u\n",
		video.received, video.skipped, video.decoded, video.shown, video.dropped, kbps,
		video.decodeAvgMs, video.decodeMaxMs, video.screenAvgMs, video.screenMaxMs,
		(int)(stats.maxGap / 10000), stats.keepAwakeSent, stats.keepAwakeFailed);

	wchar_t text[200];
	if (stats.framesReceived == 0)
	{
		swprintf_s(text, L"Connected, waiting for the video (%u KB received)", (unsigned int)(stats.bytesReceived / 1024));
	}
	else if (video.videoWidth == 0)
	{
		swprintf_s(text, L"%dx%d, waiting for a keyframe...", stats.width, stats.height);
	}
	else
	{
		// shown: frames displayed; dropped: decoded but replaced by a newer frame before the next screen refresh
		swprintf_s(text, L"%ux%u - %.0f fps - %u kbit/s - %u dropped\ndecode %.0f ms - to screen %.0f ms (max %.0f)",
			video.videoWidth, video.videoHeight, video.shown / seconds, kbps, video.dropped,
			video.decodeAvgMs, video.screenAvgMs, video.screenMaxMs);
	}
	_lastStats = stats;
	TextBlockStatus->Text = ref new String(text);
	TextBlockOverlay->Text = _fullScreen ? TextBlockStatus->Text : ref new String(L"");
}

void wp81vidplayer::MainPage::App_Suspending(Platform::Object^ sender, Windows::ApplicationModel::SuspendingEventArgs^ e)
{
	if (_player)
	{
		Disconnect("Disconnected (the application was suspended)");
	}
	if (_engine) _engine->Trim();
}

////////////////////////////////////
// Display

void wp81vidplayer::MainPage::VideoPanel_SizeChanged(Platform::Object^ sender, Windows::UI::Xaml::SizeChangedEventArgs^ e)
{
	UpdatePanelSize();
}

void wp81vidplayer::MainPage::VideoPanel_CompositionScaleChanged(SwapChainPanel^ sender, Platform::Object^ args)
{
	UpdatePanelSize();
}

// The swap chain follows the size of the panel, in physical pixels (full screen, rotation)
void wp81vidplayer::MainPage::UpdatePanelSize()
{
	if (!_engine) return;
	_engine->SetPanelSize((float)VideoPanel->ActualWidth, (float)VideoPanel->ActualHeight,
		VideoPanel->CompositionScaleX, VideoPanel->CompositionScaleY);
}

void wp81vidplayer::MainPage::SetFullScreen(bool fullScreen)
{
	if (fullScreen && !IsStateMain()) return;
	_fullScreen = fullScreen;
	Windows::UI::Xaml::Visibility controls = fullScreen ? Windows::UI::Xaml::Visibility::Collapsed : Windows::UI::Xaml::Visibility::Visible;
	PanelControls->Visibility = controls;
	BottomAppBar->Visibility = controls;
	TextBlockOverlay->Text = (fullScreen && _player) ? TextBlockStatus->Text : ref new String(L"");

	StatusBar^ statusBar = StatusBar::GetForCurrentView();
	if (fullScreen)
	{
		statusBar->HideAsync();
	}
	else
	{
		statusBar->ShowAsync();
	}
}

void wp81vidplayer::MainPage::UpdateAppBar()
{
	bool main = IsStateMain();
	bool playing = (bool)_player;
	ConnectAppBarButton->Visibility = (main && !playing) ? Windows::UI::Xaml::Visibility::Visible : Windows::UI::Xaml::Visibility::Collapsed;
	DisconnectAppBarButton->Visibility = (main && playing) ? Windows::UI::Xaml::Visibility::Visible : Windows::UI::Xaml::Visibility::Collapsed;
	FullScreenAppBarButton->Visibility = main ? Windows::UI::Xaml::Visibility::Visible : Windows::UI::Xaml::Visibility::Collapsed;
	HelpAppBarButton->Visibility = main ? Windows::UI::Xaml::Visibility::Visible : Windows::UI::Xaml::Visibility::Collapsed;
}

////////////////////////////////////

void wp81vidplayer::MainPage::StateMain()
{
	PanelMain->Visibility = Windows::UI::Xaml::Visibility::Visible;
	PanelHelp->Visibility = Windows::UI::Xaml::Visibility::Collapsed;
	UpdateAppBar();
}

void wp81vidplayer::MainPage::StateHelp()
{
	SetFullScreen(false);
	PanelMain->Visibility = Windows::UI::Xaml::Visibility::Collapsed;
	PanelHelp->Visibility = Windows::UI::Xaml::Visibility::Visible;
	UpdateAppBar();
}

bool wp81vidplayer::MainPage::IsStateMain()
{
	return PanelMain->Visibility == Windows::UI::Xaml::Visibility::Visible;
}
