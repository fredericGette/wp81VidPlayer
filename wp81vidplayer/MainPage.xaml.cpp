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
using namespace Windows::Media::Core;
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
}

MainPage::MainPage() :
	_generation(0),
	_displayRequested(false),
	_fullScreen(false)
{
	InitializeComponent();
	memset(&_lastStats, 0, sizeof(_lastStats));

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

	char buffer[100];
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

	// The callbacks come from the network/media threads: back to the UI thread, and ignore an old player.
	unsigned int generation = ++_generation;
	CoreDispatcher^ dispatcher = Dispatcher;
	WeakReference weakPage(this);
	StreamPlayer::ReadyCallback ready = [dispatcher, weakPage, generation](MediaStreamSource^ source, int width, int height)
	{
		dispatcher->RunAsync(CoreDispatcherPriority::Normal, ref new DispatchedHandler([weakPage, generation, source, width, height]()
		{
			MainPage^ page = weakPage.Resolve<MainPage>();
			if (page != nullptr) page->OnPlayerReady(generation, source, width, height);
		}));
	};
	StreamPlayer::StoppedCallback stopped = [dispatcher, weakPage, generation](String^ reason)
	{
		dispatcher->RunAsync(CoreDispatcherPriority::Normal, ref new DispatchedHandler([weakPage, generation, reason]()
		{
			MainPage^ page = weakPage.Resolve<MainPage>();
			if (page != nullptr) page->OnPlayerStopped(generation, reason);
		}));
	};

	memset(&_lastStats, 0, sizeof(_lastStats));
	_player = std::make_shared<StreamPlayer>(ready, stopped);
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
	VideoElement->Stop();
	VideoElement->Source = nullptr;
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

void wp81vidplayer::MainPage::OnPlayerReady(unsigned int generation, MediaStreamSource^ source, int width, int height)
{
	if (generation != _generation || !_player) return;
	wchar_t text[64];
	swprintf_s(text, L"%dx%d, starting...", width, height);
	TextBlockStatus->Text = ref new String(text);
	VideoElement->SetMediaStreamSource(source);
}

void wp81vidplayer::MainPage::OnPlayerStopped(unsigned int generation, String^ reason)
{
	if (generation != _generation) return;
	Disconnect(Trim(reason));
}

void wp81vidplayer::MainPage::VideoElement_CurrentStateChanged(Platform::Object^ sender, Windows::UI::Xaml::RoutedEventArgs^ e)
{
	Debug("MediaElement state %d\n", (int)VideoElement->CurrentState);
	if (VideoElement->CurrentState == MediaElementState::Playing && _player)
	{
		// The presentation clock starts: timestamp the next frames on it
		_player->SyncClock(VideoElement->Position);
	}
}

void wp81vidplayer::MainPage::VideoElement_MediaFailed(Platform::Object^ sender, Windows::UI::Xaml::ExceptionRoutedEventArgs^ e)
{
	DebugString(L"MediaFailed: ", e->ErrorMessage);
	if (!_player) return;
	Disconnect(ref new String(L"Playback error: ") + e->ErrorMessage);
}

void wp81vidplayer::MainPage::VideoElement_MediaEnded(Platform::Object^ sender, Windows::UI::Xaml::RoutedEventArgs^ e)
{
	Debug("MediaEnded\n");
	if (!_player) return;
	Disconnect("The video stream ended");
}

void wp81vidplayer::MainPage::StatsTimer_Tick(Platform::Object^ sender, Platform::Object^ e)
{
	if (!_player) return;

	StreamPlayer::Stats stats = _player->GetStats();
	Debug("rx %u dlv %u drop %u q %u pend %d ts %d pos %d st %d\n",
		stats.framesReceived, stats.framesDelivered, stats.framesDropped, stats.queued, (int)stats.requestPending,
		(int)(stats.lastTimestamp / 10000), (int)(VideoElement->Position.Duration / 10000), (int)VideoElement->CurrentState);
	if (VideoElement->CurrentState == MediaElementState::Playing)
	{
		_player->SyncClock(VideoElement->Position);
	}

	wchar_t text[128];
	if (stats.framesReceived == 0)
	{
		swprintf_s(text, L"Connected, waiting for the video (%u KB received)", (unsigned int)(stats.bytesReceived / 1024));
	}
	else
	{
		unsigned int fps = stats.framesDelivered - _lastStats.framesDelivered;
		unsigned int kbps = (unsigned int)((stats.bytesReceived - _lastStats.bytesReceived) * 8 / 1000);
		int len = swprintf_s(text, L"%dx%d - %u fps - %u kbit/s", stats.width, stats.height, fps, kbps);
		if (stats.framesDropped > 0 && len > 0)
		{
			swprintf_s(text + len, _countof(text) - len, L" - %u dropped", stats.framesDropped);
		}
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
}

////////////////////////////////////
// Display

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
