//
// MainPage.xaml.h
// Declaration of the MainPage class.
//

#pragma once

#include "MainPage.g.h"
#include "StreamPlayer.h"

namespace wp81vidplayer
{
	/// <summary>
	/// Main page of the application.
	/// </summary>
	public ref class MainPage sealed
	{
	public:
		MainPage();

		void HardwareButtons_BackPressed(Object ^ sender, Windows::Phone::UI::Input::BackPressedEventArgs ^ e);

	protected:
		virtual void OnNavigatedTo(Windows::UI::Xaml::Navigation::NavigationEventArgs^ e) override;
	private:
		void AppBarButton_Click(Platform::Object^ sender, Windows::UI::Xaml::RoutedEventArgs^ e);
		void Video_Tapped(Platform::Object^ sender, Windows::UI::Xaml::Input::TappedRoutedEventArgs^ e);
		void VideoElement_CurrentStateChanged(Platform::Object^ sender, Windows::UI::Xaml::RoutedEventArgs^ e);
		void VideoElement_MediaFailed(Platform::Object^ sender, Windows::UI::Xaml::ExceptionRoutedEventArgs^ e);
		void VideoElement_MediaEnded(Platform::Object^ sender, Windows::UI::Xaml::RoutedEventArgs^ e);
		void StatsTimer_Tick(Platform::Object^ sender, Platform::Object^ e);
		void App_Suspending(Platform::Object^ sender, Windows::ApplicationModel::SuspendingEventArgs^ e);

		void Connect();
		void Disconnect(Platform::String^ status);
		void OnPlayerReady(unsigned int generation, Windows::Media::Core::MediaStreamSource^ source, int width, int height);
		void OnPlayerStopped(unsigned int generation, Platform::String^ reason);
		void SetFullScreen(bool fullScreen);
		void UpdateAppBar();

		void StateMain();
		void StateHelp();
		bool IsStateMain();

		std::shared_ptr<StreamPlayer> _player;
		unsigned int _generation;		// identifies the current player in its callbacks
		StreamPlayer::Stats _lastStats;
		Windows::UI::Xaml::DispatcherTimer^ _statsTimer;
		Windows::System::Display::DisplayRequest^ _displayRequest;
		bool _displayRequested;
		bool _fullScreen;
	};

	void Debug(const char * format, ...);
	void DebugString(const wchar_t * prefix, Platform::String^ s);

}
