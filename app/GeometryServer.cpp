#include "GeometryServer.h"

#include "TapControl.h"

#include <httplib.h>

#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace mikantap::app
{
namespace
{
// How long a client's request waits for the editor's file
constexpr auto k_fileTimeout= std::chrono::seconds(15);

const char* const k_geometryPattern= R"(/geometry/.*)";
const char* const k_glbContentType= "model/gltf-binary";

struct PendingFile
{
	bool isDone= false;
	bool isFound= false;
	std::vector<uint8_t> data;
};
} // namespace

class GeometryServer::Impl
{
public:
	explicit Impl(SendToEditor sendToEditor)
		: m_sendToEditor(std::move(sendToEditor))
	{
		m_server.Get(k_geometryPattern, [this](const httplib::Request& request, httplib::Response& response)
					 { serve(request, response); });

		m_port= m_server.bind_to_any_port("127.0.0.1");

		if (m_port > 0)
		{
			m_thread= std::thread([this] { m_server.listen_after_bind(); });
		}
	}

	~Impl()
	{
		failPending();
		m_server.stop();

		if (m_thread.joinable())
		{
			m_thread.join();
		}
	}

	int getPort() const { return m_port > 0 ? m_port : 0; }

	void onControlMessage(const std::string& message)
	{
		ControlMessage control;

		if (!parseControlMessage(message, 4, control))
		{
			return;
		}

		std::lock_guard<std::mutex> lock(m_mutex);

		if (control.verb == "part")
		{
			std::string id;
			std::vector<uint8_t> data;
			const FilePartAssembler::Result result= m_assembler.add(control.words, id, data);

			if (result != FilePartAssembler::Result::partial)
			{
				finish(id, result == FilePartAssembler::Result::complete, std::move(data));
			}
		}
		else if (control.verb == "fail" && !control.words.empty())
		{
			m_assembler.drop(control.words[0]);
			finish(control.words[0], false, {});
		}
	}

	void failPending()
	{
		std::lock_guard<std::mutex> lock(m_mutex);

		for (auto& [id, file] : m_pending)
		{
			file.isDone= true;
		}

		m_condition.notify_all();
	}

private:
	// Called with m_mutex held
	void finish(const std::string& id, bool isFound, std::vector<uint8_t> data)
	{
		const auto found= m_pending.find(id);

		if (found != m_pending.end())
		{
			found->second.isDone= true;
			found->second.isFound= isFound;
			found->second.data= std::move(data);
			m_condition.notify_all();
		}
	}

	// Runs on one of the HTTP server's threads, which it holds until the file
	// is here or will not come
	void serve(const httplib::Request& request, httplib::Response& response)
	{
		std::string id;

		{
			std::lock_guard<std::mutex> lock(m_mutex);
			id= std::to_string(m_nextId++);
			m_pending[id]= PendingFile();
		}

		PendingFile file;

		if (m_sendToEditor(formatControlMessage("get", {id, request.target})))
		{
			std::unique_lock<std::mutex> lock(m_mutex);

			m_condition.wait_for(lock, k_fileTimeout, [&] { return m_pending[id].isDone; });
			file= std::move(m_pending[id]);
			m_pending.erase(id);
			m_assembler.drop(id);
		}
		else
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_pending.erase(id);
		}

		if (file.isDone && file.isFound)
		{
			response.set_content(std::string(file.data.begin(), file.data.end()), k_glbContentType);
		}
		else
		{
			response.status= file.isDone ? 404 : 504;
		}
	}

	const SendToEditor m_sendToEditor;
	httplib::Server m_server;
	std::thread m_thread;
	int m_port= 0;

	std::mutex m_mutex;
	std::condition_variable m_condition;
	std::map<std::string, PendingFile> m_pending;
	FilePartAssembler m_assembler;
	uint64_t m_nextId= 1;
};

GeometryServer::GeometryServer(SendToEditor sendToEditor)
	: m_impl(std::make_unique<Impl>(std::move(sendToEditor)))
{
}

GeometryServer::~GeometryServer()= default;

int GeometryServer::getPort() const { return m_impl->getPort(); }

void GeometryServer::onControlMessage(const std::string& message) { m_impl->onControlMessage(message); }

void GeometryServer::failPending() { m_impl->failPending(); }
} // namespace mikantap::app
