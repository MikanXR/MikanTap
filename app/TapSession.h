#pragma once

#include "CaptureSource.h"
#include "ClientProxy.h"
#include "SpoutCapture.h"
#include "TapLink.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <fstream>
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
// It owns the link to the editor (a TapSender over a RelaySignaling), the
// capture, and one worker thread. The worker does all the work at the frame
// rate: it captures and sends the picture. A Mikan client's publish wakes it
// ahead of its time, so the frame goes out when it is published, and a
// client's frame is sent again only when no new one has come for a while. The TapSender's callbacks arrive
// on its own threads, so they only queue what they were told for the worker.
//
// A session sends one of two things. A Spout sender's picture, and nothing
// else. Or a Mikan client's color, depth and shadow: then the session also
// stands in for the editor on this machine, passing the client's requests to
// the editor and the editor's replies and events back, and serving the
// client the files it fetches from the editor over HTTP.
//
// A lobby whose editor is away is tried again every few seconds, each time
// with a link of its own, until the editor is there or the session is stopped.
//
// The thread that made the session reads its state through getSnapshot() and
// getPreview(), and may stop it at any time.

namespace mikantap
{
class GpuAtlas;
class GpuContext;
} // namespace mikantap

namespace mikantap::app
{
class GeometryServer;

enum class TapMode
{
	// One Spout sender's picture
	spoutSender,
	// A Mikan client on this machine, which connects to the session as it
	// would to an editor
	mikanClient,
};

struct TapSessionSettings
{
	TapMode mode= TapMode::spoutSender;
	// Where a Mikan client finds the stand-in, in mikanClient mode
	int clientPort= k_editorClientPort;
	std::string relayUrl;
	std::string lobbyCode;
	// The name the editor shows for this end
	std::string displayName;
	// The Spout sender, in spoutSender mode
	std::string senderName;
	// Take only a path through the relay's TURN servers, for testing them
	bool forceRelay= false;
	int fps= 60;
	// Capture to textures and build the atlas on the graphics card. Off, every
	// picture is copied to memory and the atlas is built there.
	bool useGpu= true;
	// A file that gets one row for each frame sent, for measuring. Empty
	// writes none.
	std::string frameLogPath;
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
	// The atlas is built on the graphics card, and why not when it is not and
	// was meant to be
	bool isAtlasOnGpu= false;
	std::string gpuNote;

	CaptureStatus capture;

	TapMode mode= TapMode::spoutSender;
	// The stand-in and its client, in mikanClient mode
	ClientProxyStatus client;
};

const char* describeLinkState(LinkState state, bool isAwaitingAccept= false);
// The stand-in and its client in a few words: why it is not listening, that
// it waits for a client, or which client it serves and from which camera
std::string describeClient(const ClientProxyStatus& client);
// The link as the snapshot has it, a wait for the editor included
const char* describeLink(const TapSessionSnapshot& snapshot);

class TapSession
{
public:
	// The session starts at once. Its capture and its atlas use a Direct3D 11
	// device of the session's own, so the UI's device is never touched by the
	// worker.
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
	// Called from the stand-in's threads and the geometry server's
	bool sendToEditor(const std::string& message);
	// Called from the TapSender's threads
	void onEditorMessage(const std::string& message);
	// Called from the stand-in's threads
	void onClientPublish();
	// Sleeps until the next frame is due, or until the client publishes
	void waitForNextFrame(std::chrono::steady_clock::time_point due, std::chrono::steady_clock::time_point earliest);
	void followClient();
	std::unique_ptr<CaptureSource> makeSource() const;
	void leaveGpu(const std::string& reason);
	void capturePicture();
	void submitPicture();
	// Hands the frame to the sender, as textures or as pixels
	void sendPicture();
	void updateSnapshot();
	void updatePreview();

	TapSessionSettings m_settings;

	// The link's state changes, written by the TapSender's threads and read by
	// the worker
	std::mutex m_eventMutex;
	std::deque<LinkState> m_linkStates;

	// The device the pictures are captured and drawn on. Null when they go
	// through memory. Declared before what uses it, so it is destroyed after.
	std::unique_ptr<GpuContext> m_gpu;
	// An atlas pass of the session's own, for the preview alone
	std::unique_ptr<GpuAtlas> m_previewPass;
	std::string m_gpuNote;

	// The worker's own state
	// Null in mikanClient mode until the client has said where its pictures are
	std::unique_ptr<CaptureSource> m_source;
	ClientTarget m_sourceTarget;
	LinkState m_linkState= LinkState::waiting;
	bool m_hasConnected= false;
	// The editor was away at the last try, and when the next try is due
	bool m_isWaitingForEditor= false;
	std::chrono::steady_clock::time_point m_nextTryTime;
	CapturedFrame m_frame;
	bool m_hasPicture= false;
	// The frame has changed since it was last submitted
	bool m_isFrameNew= false;
	// The publish the frame was captured after: the frame index the client
	// gave it and when it passed through the stand-in. -1 and 0 for a Spout
	// sender's picture.
	int64_t m_framePublishedIndex= -1;
	int64_t m_framePublishMicros= 0;
	// One row for each frame sent, when the settings name a file for it
	std::ofstream m_frameLog;
	int64_t m_frameLogFlushMicros= 0;
	uint64_t m_pictureSerial= 0;
	std::chrono::steady_clock::time_point m_lastPreviewTime;

	// Read by the UI thread
	mutable std::mutex m_snapshotMutex;
	TapSessionSnapshot m_snapshot;
	std::vector<uint8_t> m_previewPixels;
	int m_previewWidth= 0;
	int m_previewHeight= 0;
	uint64_t m_previewSerial= 0;

	// The client has published since the worker last looked, written by the
	// stand-in's threads
	std::mutex m_wakeMutex;
	std::condition_variable m_wakeCondition;
	bool m_isPublishWaiting= false;

	std::atomic<bool> m_isStopping{false};
	std::thread m_worker;

	// The stand-in for the editor and the files it serves, in mikanClient mode
	std::unique_ptr<GeometryServer> m_geometry;
	std::unique_ptr<ClientProxy> m_proxy;

	// Held to replace the sender and to send on it from a thread other than
	// the worker
	std::mutex m_senderMutex;
	// Declared last, so it is destroyed first: its callbacks use what is above.
	std::unique_ptr<TapSender> m_sender;
};
} // namespace mikantap::app
