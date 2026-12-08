#pragma once

#include "SpoutCapture.h"
#include "TapLink.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mikantap
{
class TapSender;
}

// One run of MikanTap: from joining the editor's lobby to closing the link.
//
// It owns the link to the editor (a TapSender over a RelaySignaling), the Spout
// capture, and one worker thread. The worker does all the work at the frame
// rate: it captures and sends the picture. Pictures are all the editor is
// sent. The TapSender's callbacks arrive on its own threads, so they only
// queue what they were told for the worker.
//
// A lobby whose editor is away is tried again every few seconds, each time
// with a link of its own, until the editor is there or the session is stopped.
//
// The thread that made the session reads its state through getSnapshot() and
// getPreview(), and may stop it at any time.

namespace mikantap::app
{
struct TapSessionSettings
{
	std::string relayUrl;
	std::string lobbyCode;
	// The name the editor shows for this end
	std::string displayName;
	std::string senderName;
	// Take only a path through the relay's TURN servers, for testing them
	bool forceRelay= false;
	int fps= 60;
};

// Everything the UI shows, copied out in one piece
struct TapSessionSnapshot
{
	bool isRunning= false;

	// The link
	LinkState linkState= LinkState::waiting;
	// The tap has offered the connection and the person at the editor has yet to accept it
	bool isAwaitingAccept= false;
	// The lobby is a held one and the editor has not opened it. The session
	// keeps trying, so this is not an end, whatever linkState reads.
	bool isWaitingForEditor= false;
	bool hasConnected= false;
	std::string endReason;
	bool isRelayed= false;
	int targetKbps= 0;
	int actualKbps= 0;
	double roundTripMs= 0.0;
	// True while the link is too slow to be of use
	bool isAtFloor= false;

	// The encoder and the pictures it was given
	std::string encoderDescription;
	std::string encoderError;
	int pictureWidth= 0;
	int pictureHeight= 0;

	CaptureStatus capture;
};

const char* describeLinkState(LinkState state, bool isAwaitingAccept= false);
// The link as the snapshot has it, a wait for the editor included
const char* describeLink(const TapSessionSnapshot& snapshot);

class TapSession
{
public:
	// The session starts at once. Its capture reads through a Direct3D 11
	// device of its own, so the UI's device is never touched by the worker.
	explicit TapSession(const TapSessionSettings& settings);
	// Stops the session if stop() was not called
	~TapSession();

	TapSession(const TapSession&)= delete;
	TapSession& operator=(const TapSession&)= delete;

	// Closes the link. Blocks until the worker is done.
	void stop();

	TapSessionSnapshot getSnapshot() const;

	// Copies the newest picture when it is newer than the one counted by
	// inOutSerial. Rows packed, RGBA, first row at the top.
	bool getPreview(uint64_t& inOutSerial, std::vector<uint8_t>& outPixels, int& outWidth, int& outHeight) const;

private:
	void queueLinkState(LinkState state);
	void openLink();
	void runWorker();
	void handleLinkStates();
	void waitForEditor();
	void capturePicture();
	void submitPicture();
	void updateSnapshot();
	void updatePreview();

	TapSessionSettings m_settings;

	// The link's state changes, written by the TapSender's threads and read by
	// the worker
	std::mutex m_eventMutex;
	std::deque<LinkState> m_linkStates;

	// The worker's own state
	std::unique_ptr<SpoutCapture> m_capture;
	LinkState m_linkState= LinkState::waiting;
	bool m_hasConnected= false;
	// The editor was away at the last try, and when the next try is due
	bool m_isWaitingForEditor= false;
	std::chrono::steady_clock::time_point m_nextTryTime;
	std::vector<uint8_t> m_picture;
	int m_pictureWidth= 0;
	int m_pictureHeight= 0;
	bool m_hasPicture= false;
	uint64_t m_pictureSerial= 0;
	std::chrono::steady_clock::time_point m_lastPreviewTime;

	// Read by the UI thread
	mutable std::mutex m_snapshotMutex;
	TapSessionSnapshot m_snapshot;
	std::vector<uint8_t> m_previewPixels;
	int m_previewWidth= 0;
	int m_previewHeight= 0;
	uint64_t m_previewSerial= 0;

	std::atomic<bool> m_isStopping{false};
	std::thread m_worker;

	// Declared last, so it is destroyed first: its callbacks use what is above.
	std::unique_ptr<TapSender> m_sender;
};
} // namespace mikantap::app
