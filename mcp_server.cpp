#include "mcp_server.h"
#include "mcp_constants.h"
#include "mcp_transport.h"

#include <string>
#include <exception>
#include <thread>
#include <mutex>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <vector>
#include <utility>

namespace mcpp_async {

    using json::addStr;
    using json::addInt;
    using json::addBool;
    using json::addVal;
    using json::addKeyVal;
    using json::pushStr;
    using json::serialize;
    using json::parseInto;

    namespace {
        class ThreadPool {
        public:
            explicit ThreadPool(int workers) : stop_(false) {
                if (workers < 1) workers = 1;
                for (int i = 0; i < workers; ++i) {
                    threads_.push_back(std::thread(&ThreadPool::workerLoop, this));
                }
            }
            ~ThreadPool() {
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    stop_ = true;
                }
                cv_.notify_all();
                for (size_t i = 0; i < threads_.size(); ++i) {
                    threads_[i].join();
                }
            }
            void submit(std::function<void()> task) {
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    queue_.push_back(std::move(task));
                }
                cv_.notify_one();
            }
        private:
            void workerLoop() {
                for (;;) {
                    std::function<void()> task;
                    {
                        std::unique_lock<std::mutex> lk(mtx_);
                        cv_.wait(lk, [this] { return stop_ || !queue_.empty(); });
                        if (stop_ && queue_.empty()) return; // drained and stopping
                        task = std::move(queue_.front());
                        queue_.pop_front();
                    }
                    task(); //run the request off the read thread
                }
            }
            std::vector<std::thread> threads_;
            std::deque<std::function<void()> > queue_;
            std::mutex mtx_;
            std::condition_variable cv_;
            bool stop_;
        };

        const char* propTypeName(PropertyType t) {
            switch (t) {
            case PropertyType::String:  return valSchemaString;
            case PropertyType::Number:  return valSchemaNumber;
            case PropertyType::Integer: return valSchemaInteger;
            case PropertyType::Boolean: return valSchemaBoolean;
            case PropertyType::Object:  return valSchemaObject;
            case PropertyType::Array:   return valSchemaArray;
            }
            return valSchemaString;
        }

        // as of now this only applies to latest version
        bool isCacheableMethod(const std::string& m) {
            return m == mtdToolsList || m == mtdResourcesList || m == mtdResourcesTemplatesList ||
                m == mtdResourcesRead || m == mtdPromptsList || m == mtdServerDiscover;
        }

        int logRank(const std::string& lvl) {
            if (lvl == "debug")     return 0;
            if (lvl == "info")      return 1;
            if (lvl == "notice")    return 2;
            if (lvl == "warning")   return 3;
            if (lvl == "error")     return 4;
            if (lvl == "critical")  return 5;
            if (lvl == "alert")     return 6;
            if (lvl == "emergency") return 7;
            return 1;
        }

        rj::Value propertySchema(const ToolParameter& p, Alloc& a) {
            rj::Value pj(rj::kObjectType);
            addStr(pj, fldType, propTypeName(p.type), a);
            if (!p.description.empty()) {
                addStr(pj, fldDescription, p.description, a);
            }
            if (p.type == PropertyType::Array && !p.itemType.empty()) {
                rj::Value items(rj::kObjectType);
                addStr(items, fldType, p.itemType, a);
                addVal(pj, fldItems, items, a);
            }
            if (!p.enumValues.empty()) {
                rj::Value e(rj::kArrayType);
                for (size_t k = 0; k < p.enumValues.size(); ++k) pushStr(e, p.enumValues[k], a);
                addVal(pj, fldEnum, e, a);
            }
            return pj;
        }

        rj::Value objectSchema(const vector<ToolParameter>& params, Alloc& a) {
            rj::Value schema(rj::kObjectType);
            addStr(schema, fldType, valSchemaObject, a);
            rj::Value props(rj::kObjectType), required(rj::kArrayType);
            for (size_t i = 0; i < params.size(); ++i) {
                const ToolParameter& p = params[i];
                rj::Value pj = propertySchema(p, a);
                addKeyVal(props, p.name, pj, a);
                if (p.required) {
                    pushStr(required, p.name, a);
                }
            }
            addVal(schema, fldProperties, props, a);
            if (!required.Empty()) addVal(schema, fldRequired, required, a);
            return schema;
        }

        rj::Value toolValue(const Tool& t, Alloc& a) {
            rj::Value j(rj::kObjectType);
            addStr(j, fldName, t.name, a);
            if (!t.title.empty()) {
                addStr(j, fldTitle, t.title, a);
            }
            if (!t.description.empty()) {
                addStr(j, fldDescription, t.description, a);
            }

            rj::Value schema;
            if (!t.customInputSchema.empty() && parseInto(t.customInputSchema, schema, a)) {
                addVal(j, fldInputSchema, schema, a);
            }
            else {
                schema = objectSchema(t.properties, a);
                addVal(j, fldInputSchema, schema, a);
            }

            if (!t.outputSchema.empty()) {
                rj::Value os; if (parseInto(t.outputSchema, os, a)) {
                    addVal(j, fldOutputSchema, os, a);
                }
            }
            return j;
        }

        rj::Value contentValue(const Content& c, Alloc& a) {
            rj::Value j(rj::kObjectType);
            switch (c.kind) {
            case Content::Kind::Text:
                addStr(j, fldType, valTypeText, a);
                addStr(j, fldText, c.text, a);
                break;
            case Content::Kind::Image:
                addStr(j, fldType, valTypeImage, a);
                addStr(j, fldData, c.data, a);
                addStr(j, fldMimeType, c.mimeType, a);
                break;
            case Content::Kind::Audio:
                addStr(j, fldType, valTypeAudio, a);
                addStr(j, fldData, c.data, a);
                addStr(j, fldMimeType, c.mimeType, a);
                break;
            case Content::Kind::ResourceLink:
                addStr(j, fldType, valTypeResourceLink, a);
                addStr(j, fldUri, c.uri, a);
                addStr(j, fldName, c.name, a);
                if (!c.mimeType.empty())    addStr(j, fldMimeType, c.mimeType, a);
                if (!c.description.empty()) addStr(j, fldDescription, c.description, a);
                break;
            case Content::Kind::EmbeddedResource: {
                addStr(j, fldType, valTypeResource, a);
                rj::Value r(rj::kObjectType);
                addStr(r, fldUri, c.uri, a);
                if (!c.mimeType.empty()) addStr(r, fldMimeType, c.mimeType, a);
                if (!c.blob.empty()) addStr(r, fldBlob, c.blob, a);
                else                 addStr(r, fldText, c.text, a);
                addVal(j, fldResource, r, a);
                break;
            }
            }
            return j;
        }

        bool validateToolArgs(const Tool& tool, const rj::Value& args, std::string& err) {
            for (size_t i = 0; i < tool.properties.size(); ++i) {
                const ToolParameter& p = tool.properties[i];
                const rj::Value* v = args::get(args, p.name.c_str());
                if (!v || v->IsNull()) { // some clients send null for an argument they leave out
                    if (p.required) { err = "Missing required argument: " + p.name; return false; }
                    continue;
                }
                bool ok = true;
                switch (p.type) {
                case PropertyType::String:  ok = v->IsString(); break;
                case PropertyType::Number:  ok = v->IsNumber(); break;
                case PropertyType::Integer: ok = v->IsInt64() || v->IsUint64(); break;
                case PropertyType::Boolean: ok = v->IsBool();   break;
                case PropertyType::Array:   ok = v->IsArray();  break;
                case PropertyType::Object:  ok = v->IsObject(); break;
                }
                if (!ok) {
                    err = "Argument '" + p.name + "' should be of type " + propTypeName(p.type); return false;
                }
            }
            return true;
        }

        bool elicitRequestValue(const Elicitation& e, rj::Value& req, std::string& err, Alloc& a) {
            req.SetObject();
            addStr(req, fldMethod, mtdElicitationCreate, a);

            rj::Value p(rj::kObjectType);
            addStr(p, fldMode, e.isUrl() ? valModeUrl : valModeForm, a);
            addStr(p, fldMessage, e.message, a);
            if (e.isUrl()) {
                if (e.elicitationId.empty()) {
                    err = "Elicitation '" + e.key + "' has no elicitationId";
                    return false;
                }
                addStr(p, fldElicitationId, e.elicitationId, a);
                addStr(p, fldUrl, e.url, a);
            }
            else {
                rj::Value schema;
                if (!e.schema.empty()) {
                    if (!parseInto(e.schema, schema, a)) {
                        err = "Elicitation '" + e.key + "' has a schema that is not valid JSON";
                        return false;
                    }
                }
                else {
                    for (size_t i = 0; i < e.fields.size(); ++i) {
                        PropertyType t = e.fields[i].type;
                        if (t == PropertyType::Object || t == PropertyType::Array) {
                            err = "Elicitation '" + e.key + "' field '" + e.fields[i].name + "' must be a string, number, integer or boolean";
                            return false;
                        }
                    }
                    schema = objectSchema(e.fields, a);
                }
                addVal(p, fldRequestedSchema, schema, a);
            }
            addVal(req, fldParams, p, a);
            return true;
        }

        struct ElicitCaps {
            bool form;
            bool url;
            ElicitCaps() : form(false), url(false) {}
        };

        ElicitCaps clientElicitCaps(const rj::Value& params) {
            ElicitCaps c;
            const rj::Value* meta = args::get(params, fldMeta);
            const rj::Value* caps = meta ? args::get(*meta, kMetaClientCapabilities) : 0;
            const rj::Value* el = caps ? args::get(*caps, fldElicitation) : 0;
            if (!el || !el->IsObject()) return c;
            if (el->ObjectEmpty()) { c.form = true; return c; }
            c.form = args::has(*el, fldForm);
            c.url = args::has(*el, fldUrl);
            return c;
        }
    }

    Server::Server(const std::string& name, const std::string& version) : name_(name), version_(version), cacheTtlMs_(0), cacheScope_("private"), initialized_(false), transport_(0), maxThreads_(0) {}
    Server::~Server() {}

    int Server::run() {
        StdioTransport transport;
        return run(transport);
    }

    int Server::run(Transport& transport) {
        transport_ = &transport;
        {
            ThreadPool pool(workerCount());

            std::string line;
            while (transport.readLine(line)) {
                Incoming in = preview(line);

                // Notifications/cancelled, method/initialize and ping run inline, so busy workers can't hold them up
                if (in.method == ntfCancelled) {
                    if (!in.cancelId.empty()) markCancelled(in.cancelId);
                    continue;
                }
                if (in.method == mtdInitialize || in.method == ntfInitialized || in.method == mtdPing) {
                    handleAndSend(line);
                    continue;
                }

                // for a normal request, register a cancel flag, then run it on the pool
                if (!in.id.empty()) registerCancel(in.id);
                std::string raw = line, reqId = in.id;
                pool.submit([this, raw, reqId]() { runRequest(raw, reqId); });
            }
        } // the pool finishes what was already asked, and those replies still need the transport

        transport_ = 0;
        return 0;
    }

    int Server::workerCount() const {
        if (maxThreads_ > 0) return maxThreads_;
        unsigned hc = std::thread::hardware_concurrency();
        return hc ? (int)hc : 4;
    }

    // Peek at a line to pull out its method and id without a full dispatch
    Server::Incoming Server::preview(const std::string& line) const {
        Incoming in;
        std::string text = stripBomAndTrim(line);
        if (text.empty() || !json::withinDepth(text.c_str(), text.size())) return in;

        rj::Document d;
        d.Parse(text.c_str(), text.size());
        if (d.HasParseError() || !d.IsObject()) return in;

        const rj::Value* m = args::get(d, fldMethod);
        if (m && m->IsString()) in.method = m->GetString();

        const rj::Value* id = args::get(d, fldId);
        if (id && !id->IsNull()) in.id = serialize(*id);

        if (in.method == ntfCancelled) {
            const rj::Value* params = args::get(d, fldParams);
            const rj::Value* rid = params ? args::get(*params, fldRequestId) : 0;
            if (rid) in.cancelId = serialize(*rid);
        }
        return in;
    }

    void Server::handleAndSend(const std::string& line) {
        std::string resp = handleLine(line);
        if (!resp.empty()) sendLine(resp);
    }

    void Server::runRequest(const std::string& line, const std::string& id) {
        handleAndSend(line);
        if (!id.empty()) clearCancel(id);
    }

    // task cancellations
    void Server::registerCancel(const std::string& id) {
        std::lock_guard<std::mutex> lk(stateMutex_);
        cancels_[id] = std::make_shared<std::atomic<bool>>(false);
    }
    void Server::markCancelled(const std::string& id) {
        std::lock_guard<std::mutex> lk(stateMutex_);
        std::map<std::string, std::shared_ptr<std::atomic<bool>> >::iterator it = cancels_.find(id);
        if (it != cancels_.end()) it->second->store(true);
    }
    void Server::clearCancel(const std::string& id) {
        std::lock_guard<std::mutex> lk(stateMutex_);
        cancels_.erase(id);
    }
    std::shared_ptr<std::atomic<bool>> Server::cancelFlagFor(const std::string& id) {
        std::lock_guard<std::mutex> lk(stateMutex_);
        std::map<std::string, std::shared_ptr<std::atomic<bool>> >::iterator it = cancels_.find(id);
        if (it != cancels_.end()) return it->second;
        return std::shared_ptr<std::atomic<bool>>();
    }

    void Server::buildServerInfo(rj::Value& out, Alloc& a) const {
        out.SetObject();
        addStr(out, fldName, name_, a);
        addStr(out, fldVersion, version_, a);
    }

    void RequestContext::progress(double progress, double total, const std::string& message) {
        if (!hasProgressToken || !progressToken_ || !server_) return;
        rj::Document d; d.SetObject();
        Alloc& a = d.GetAllocator();
        rj::Value tok; tok.CopyFrom(*progressToken_, a); // echo the client's token
        d.AddMember(rj::StringRef(fldProgressToken), tok, a);
        d.AddMember(rj::StringRef(fldProgress), rj::Value(progress), a);
        if (total >= 0) {
            d.AddMember(rj::StringRef(fldTotal), rj::Value(total), a);
        }
        if (!message.empty()) {
            addStr(d, fldMessage, message, a);
        }
        send(ntfProgress, &d);
    }

    void RequestContext::send(const std::string& notification, const rj::Value* params) {
        std::string line = Server::notificationLine(notification, params);
        if (sink_) sink_(line);
        else server_->sendLine(line);
    }

    void Server::addTool(const Tool& tool, ToolHandler handler) {
        ToolEntry e;
        e.tool = tool;
        e.handler = handler;
        tools_.push_back(e);
    }

    void Server::addToolCtx(const Tool& tool, ToolHandlerCtx handler) {
        ToolEntry e;
        e.tool = tool;
        e.handlerCtx = handler;
        e.ctx = true;
        tools_.push_back(e);
    }

    const Server::ToolEntry* Server::findTool(const std::string& name) const {
        for (size_t i = 0; i < tools_.size(); ++i) {
            if (tools_[i].tool.name == name) {
                return &tools_[i];
            }
        }
        return nullptr;
    }

    void Server::addCapabilities(rj::Value& result, Alloc& a) const {
        rj::Value caps(rj::kObjectType);
        if (!tools_.empty()) {
            rj::Value toolsCap(rj::kObjectType);
            addBool(toolsCap, fldListChanged, true, a);
            addVal(caps, fldTools, toolsCap, a);
        }
        addVal(result, fldCapabilities, caps, a);
    }

    // all outbound bytes go through the transport. Serialized so responses and
    // notifications from different worker threads never interleave
    void Server::sendLine(const std::string& line) {
        std::lock_guard<std::mutex> lock(outMutex_);
        if (transport_) {
            transport_->writeLine(line);
        }
    }

    std::string Server::notificationLine(const std::string& method, const rj::Value* params) {
        rj::Document env; env.SetObject();
        Alloc& a = env.GetAllocator();
        addStr(env, fldJsonrpc, kJsonRpcVersion, a);
        addStr(env, fldMethod, method, a);
        if (params) {
            rj::Value p; p.CopyFrom(*params, a);
            env.AddMember(rj::StringRef(fldParams), p, a);
        }
        return serialize(env);
    }

    void Server::sendNotification(const std::string& method, const std::string& rawJsonParams) {
        rj::Document p;
        bool ok = !rawJsonParams.empty() && parseInto(rawJsonParams, p, p.GetAllocator());
        sendLine(notificationLine(method, ok ? &p : 0));
    }

    void Server::sendNotificationDoc(const std::string & method, rj::Document& params) {
        sendLine(notificationLine(method, &params));
    }

    void Server::notifyToolsListChanged() {
        sendNotification(ntfToolsListChanged, "{}");
    }

    bool Server::logEnabled(const std::string& level) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        return loggingLevel_.empty() || logRank(level) >= logRank(loggingLevel_);
    }

    void Server::logMessage(const std::string& level, const std::string& message, const std::string& logger) {
        if (!logEnabled(level)) return;
        rj::Document d; d.SetObject();
        Alloc& a = d.GetAllocator();
        addStr(d, fldLevel, level, a);
        if (!logger.empty()) {
            addStr(d, fldLogger, logger, a);
        }
        addStr(d, fldData, message, a);
        sendNotificationDoc(ntfMessage, d);
    }

    void RequestContext::log(const std::string& level, const std::string& message) {
        if (!server_ || !server_->logEnabled(level)) return;
        rj::Document d; d.SetObject();
        Alloc& a = d.GetAllocator();
        addStr(d, fldLevel, level, a);
        addStr(d, fldData, message, a);
        send(ntfMessage, &d);
    }

    void RequestContext::notify(const std::string& method, const std::string& rawJsonParams) {
        if (!server_) return;
        rj::Document p;
        bool ok = !rawJsonParams.empty() && parseInto(rawJsonParams, p, p.GetAllocator());
        send(method, ok ? &p : 0);
    }

    bool RequestContext::cancelled() const {
        return cancel_ && cancel_->load();
    }

    bool RequestContext::hasAnswer(const std::string& key) const {
        return inputResponses_ && args::get(*inputResponses_, key.c_str()) != 0;
    }

    std::string RequestContext::answerAction(const std::string& key) const {
        if (!inputResponses_) return std::string();
        const rj::Value* r = args::get(*inputResponses_, key.c_str());
        if (!r || !r->IsObject()) return std::string();
        return args::str(*r, fldAction);
    }

    bool RequestContext::accepted(const std::string& key) const {
        return answerAction(key) == valActionAccept;
    }

    const rj::Value* RequestContext::answerContent(const std::string& key) const {
        if (!inputResponses_) return 0;
        const rj::Value* r = args::get(*inputResponses_, key.c_str());
        if (!r || !r->IsObject()) return 0;
        const rj::Value* c = args::get(*r, fldContent);
        return (c && c->IsObject()) ? c : 0;
    }

    std::string Server::stripBomAndTrim(const std::string& line) {
        size_t b = 0;
        size_t e = line.size();
        if (e - b >= 3 && (unsigned char)line[b] == 0xEF && (unsigned char)line[b + 1] == 0xBB && (unsigned char)line[b + 2] == 0xBF) {
            b += 3;
        }
        while (b < e && (line[b] == ' ' || line[b] == '\t' || line[b] == '\r' || line[b] == '\n')) {
            ++b;
        }
        while (e > b && (line[e - 1] == ' ' || line[e - 1] == '\t' || line[e - 1] == '\r' || line[e - 1] == '\n')) {
            --e;
        }
        return line.substr(b, e - b);
    }

    std::string Server::finalize(const rj::Value& id, const char* method, bool stateless, rj::Document& resultDoc, bool inputRequired) {
        rj::Document env;
        env.SetObject();
        Alloc& a = env.GetAllocator();
        addStr(env, fldJsonrpc, kJsonRpcVersion, a);
        rj::Value idCopy;
        idCopy.CopyFrom(id, a);
        env.AddMember(rj::StringRef(fldId), idCopy, a);

        rj::Value result;
        result.CopyFrom(resultDoc, a);
        if (stateless) {
            addStr(result, fldResultType, inputRequired ? kResultTypeInputRequired : kResultTypeComplete, a);
            rj::Value meta(rj::kObjectType);
            rj::Value info;
            buildServerInfo(info, a);
            meta.AddMember(rj::StringRef(kMetaServerInfo), info, a);
            result.AddMember(rj::StringRef(fldMeta), meta, a);

            if (isCacheableMethod(method)) {
                addInt(result, fldTtlMs, cacheTtlMs_, a);
                addStr(result, fldCacheScope, cacheScope_, a);
            }
        }
        env.AddMember(rj::StringRef(fldResult), result, a);
        return serialize(env);
    }

    std::string Server::makeError(const rj::Value& id, int code, const  std::string& message) {
        rj::Document env; env.SetObject();
        Alloc& a = env.GetAllocator();
        addStr(env, fldJsonrpc, kJsonRpcVersion, a);
        rj::Value idCopy; idCopy.CopyFrom(id, a);
        env.AddMember(rj::StringRef(fldId), idCopy, a);
        rj::Value err(rj::kObjectType);
        addInt(err, fldCode, code, a);
        addStr(err, fldMessage, message, a);
        env.AddMember(rj::StringRef(fldError), err, a);
        return serialize(env);
    }

    std::string Server::unsupportedVersion(const rj::Value& id, const std::string& requested) {
        rj::Document env; env.SetObject();
        Alloc& a = env.GetAllocator();
        addStr(env, fldJsonrpc, kJsonRpcVersion, a);
        rj::Value idCopy; idCopy.CopyFrom(id, a);
        env.AddMember(rj::StringRef(fldId), idCopy, a);
        rj::Value data(rj::kObjectType), supported(rj::kArrayType);
        std::vector<std::string> sv = supportedProtocolVersions();
        for (size_t i = 0; i < sv.size(); ++i) pushStr(supported, sv[i], a);
        addVal(data, fldSupported, supported, a);
        addStr(data, fldRequested, requested, a);
        rj::Value err(rj::kObjectType);
        addInt(err, fldCode, kUnsupportedProtocolVersion, a);
        addStr(err, fldMessage, "Unsupported protocol version", a);
        addVal(err, fldData, data, a);
        env.AddMember(rj::StringRef(fldError), err, a);
        return serialize(env);
    }

    std::string Server::dispatchOne(const rj::Value& msg, const RequestScope* scope) {
        rj::Value nullId;

        if (!msg.IsObject()) {
            return makeError(nullId, kInvalidRequest, "Invalid Request");
        }

        const rj::Value* methodV = args::get(msg, fldMethod);
        const rj::Value* idV = args::get(msg, fldId);
        const rj::Value& id = idV ? *idV : nullId;

        if (!methodV || !methodV->IsString()) {
            if (!idV) return "";  // notification with no valid method, just ignore
            return makeError(id, kInvalidRequest, "Invalid Request");
        }
        std::string method = methodV->GetString();

        rj::Value emptyObj(rj::kObjectType);
        const rj::Value* paramsV = args::get(msg, fldParams);
        const rj::Value& params = paramsV ? *paramsV : emptyObj;

        const rj::Value* meta = args::get(params, fldMeta);
        const rj::Value* pv = meta ? args::get(*meta, kMetaProtocolVersion) : 0;
        bool stateless = (pv && pv->IsString());
        if (stateless && idV && !isStatelessVersion(pv->GetString())) {
            return unsupportedVersion(id, pv->GetString());
        }

        // handshake, notifications, and ping are always allowed
        if (method == mtdInitialize)      return onInitialize(id, params);
        if (method == mtdServerDiscover)  return onDiscover(id);
        if (method == ntfInitialized) { initialized_ = true; return ""; }
        if (method == ntfCancelled)       return "";
        if (method == mtdPing) {
            rj::Document empty; empty.SetObject();
            return finalize(id, mtdPing, stateless, empty);
        }

        // Everything else needs a completed handshake. Stateless requests carry
        // their protocol version per-call and are an exception. So are scoped (HTTP) ones: initialized_
        // isn't per client, and a client that did its handshake before a restart won't repeat it
        if (!stateless && !scope && !initialized_) {
            if (!idV) return ""; // notification before init, ignore
            return makeError(id, kInvalidRequest, "Server not initialized");
        }

        if (method == mtdToolsList)       return onToolsList(id, stateless);
        if (method == mtdToolsCall)       return onToolsCall(id, stateless, params, scope);
        if (method == mtdLoggingSetLevel) {
            {
                std::lock_guard<std::mutex> lock(stateMutex_);
                loggingLevel_ = args::str(params, fldLevel);
            }
            rj::Document empty; empty.SetObject();
            return finalize(id, mtdLoggingSetLevel, stateless, empty);
        }
        if (!idV) return ""; //unknown notification, ignore
        return makeError(id, kMethodNotFound, "Method not found: " + method);
    }

    std::string Server::handleLine(const std::string& line) {
        return handle(line, 0);
    }

    std::string Server::handleMessage(const std::string& message, const RequestScope& scope) {
        return handle(message, &scope);
    }

    std::string Server::handle(const std::string& line, const RequestScope* scope) {
        std::string text = stripBomAndTrim(line);
        if (text.empty()) return "";

        rj::Value nullId;
        if (!json::withinDepth(text.c_str(), text.size())) return makeError(nullId, kInvalidRequest, "Message is nested too deeply");

        rj::Document msg;
        msg.Parse(text.c_str(), text.size());
        if (msg.HasParseError()) return makeError(nullId, kParseError, "Parse error");

        if (msg.IsArray()) {
            std::string out;
            for (rj::SizeType i = 0; i < msg.Size(); ++i) {
                std::string r = dispatchOne(msg[i], scope);
                if (r.empty()) continue;
                out += out.empty() ? "[" : ","; //If there's at least one reply, open OR keep adding elements in the array, separated by ,
                out += r;
            }
            if (!out.empty()) out += "]"; //close
            return out;
        }
        return dispatchOne(msg, scope);
    }

    // initialize, echo the client's version if we support it.
    std::string Server::onInitialize(const rj::Value& id, const rj::Value& params) {
        rj::Document result; result.SetObject();
        Alloc& a = result.GetAllocator();

        std::string requested = args::str(params, fldProtocolVersion);
        bool supported = isStatefulVersion(requested) || isStatelessVersion(requested);
        addStr(result, fldProtocolVersion, supported ? requested.c_str() : defaultStatefulVersion(), a);

        addCapabilities(result, a);

        rj::Value info; buildServerInfo(info, a);
        addVal(result, fldServerInfo, info, a);

        if (!instructions_.empty()) {
            addStr(result, fldInstructions, instructions_.c_str(), a);
        }

        initialized_ = true;
        return finalize(id, mtdInitialize, false, result);
    }

    // server/discover
    std::string Server::onDiscover(const rj::Value& id) {
        rj::Document result; result.SetObject();
        Alloc& a = result.GetAllocator();

        rj::Value versions(rj::kArrayType);
        std::vector<std::string> sv = supportedProtocolVersions();
        for (size_t i = 0; i < sv.size(); ++i) pushStr(versions, sv[i], a);
        addVal(result, fldSupportedVersions, versions, a);

        addCapabilities(result, a);

        return finalize(id, mtdServerDiscover, true, result);
    }

    std::string Server::onToolsList(const rj::Value& id, bool stateless) {
        rj::Document result; result.SetObject();
        Alloc& a = result.GetAllocator();
        rj::Value arr(rj::kArrayType);
        for (size_t i = 0; i < tools_.size(); ++i) {
            arr.PushBack(toolValue(tools_[i].tool, a), a);
        }
        addVal(result, fldTools, arr, a);
        return finalize(id, mtdToolsList, stateless, result);
    }

    std::string Server::onToolsCall(const rj::Value& id, bool stateless, const rj::Value& params, const RequestScope* scope) {
        std::string name = args::str(params, fldName);
        if (name.empty()) {
            return makeError(id, kInvalidParams, "Missing tool name");
        }
        const ToolEntry* entry = findTool(name);
        if (!entry) {
            return makeError(id, kInvalidParams, "Unknown tool: " + name);
        }

        rj::Value emptyArgs(rj::kObjectType);
        const rj::Value* argsV = args::get(params, fldArguments);
        const rj::Value& toolArgs = argsV ? *argsV : emptyArgs;

        // validate required args plus the loose types before running the handler
        std::string verr;
        if (!validateToolArgs(entry->tool, toolArgs, verr)) {
            return makeError(id, kInvalidParams, verr);
        }

        // the client may attach a progressToken in _meta so the tool can report progress
        const rj::Value* meta = args::get(params, fldMeta);
        const rj::Value* tok = meta ? args::get(*meta, fldProgressToken) : 0;

        ElicitCaps caps = clientElicitCaps(params);
        const rj::Value* answers = args::get(params, fldInputResponses);

        // invoke the handler (ctx or plain)
        ToolResult tr;
        try {
            if (entry->ctx) {
                RequestContext ctx;
                ctx.server_ = this;
                ctx.method = mtdToolsCall;
                ctx.stateless = stateless;
                ctx.progressToken_ = tok;
                ctx.hasProgressToken = (tok != 0);
                ctx.inputResponses_ = (answers && answers->IsObject()) ? answers : 0;
                ctx.requestState_ = args::str(params, fldRequestState);
                ctx.elicitForm_ = caps.form;
                ctx.elicitUrl_ = caps.url;
                ctx.cancel_ = scope ? scope->cancel : cancelFlagFor(serialize(id));  // null if the request has no id
                if (scope) {
                    ctx.sink_ = scope->notify ? scope->notify : [](const std::string&) {};
                    ctx.principal_ = scope->principal;
                    ctx.session_ = scope->session;
                }
                tr = entry->handlerCtx ? entry->handlerCtx(toolArgs, ctx) : ToolResult::error("Tool has no handler");
            }
            else {
                tr = entry->handler ? entry->handler(toolArgs) : ToolResult::error("Tool has no handler");
            }
        }
        catch (const std::exception& ex) {
            tr = ToolResult::error(std::string("Tool error: ") + ex.what());
        }
        catch (...) {
            tr = ToolResult::error("Tool error: unknown exception");
        }

        if (!tr.elicitations.empty()) {
            if (!entry->ctx) {
                return makeError(id, kInternalError,
                    "Tool " + name + " asked for input but was added with addTool, not addToolCtx, so it can't read the answers");
            }
            if (!stateless) {
                return makeError(id, kMissingRequiredClientCapability,
                    std::string("Elicitation requires protocol version ") + kProtocolVersionLatest);
            }
            for (size_t i = 0; i < tr.elicitations.size(); ++i) {
                const Elicitation& e = tr.elicitations[i];
                if (e.isUrl() ? !caps.url : !caps.form) {
                    return makeError(id, kMissingRequiredClientCapability,
                        std::string("Client does not support ") + (e.isUrl() ? valModeUrl : valModeForm) + " mode elicitation");
                }
            }

            rj::Document ir; ir.SetObject();
            Alloc& ia = ir.GetAllocator();
            rj::Value reqs(rj::kObjectType);
            for (size_t i = 0; i < tr.elicitations.size(); ++i) {
                rj::Value r;
                std::string err;
                if (!elicitRequestValue(tr.elicitations[i], r, err, ia)) {
                    return makeError(id, kInternalError, err);
                }
                addKeyVal(reqs, tr.elicitations[i].key, r, ia);
            }
            addVal(ir, fldInputRequests, reqs, ia);
            if (!tr.requestState.empty()) {
                addStr(ir, fldRequestState, tr.requestState, ia);
            }
            return finalize(id, mtdToolsCall, stateless, ir, true);
        }

        rj::Document result; result.SetObject();
        Alloc& a = result.GetAllocator();
        rj::Value content(rj::kArrayType);
        for (size_t i = 0; i < tr.content.size(); ++i) {
            content.PushBack(contentValue(tr.content[i], a), a);
        }
        addVal(result, fldContent, content, a);
        addBool(result, fldIsError, tr.isError, a);
        if (tr.hasStructuredContent && !tr.structuredContent.empty()) {
            rj::Value sc;
            if (parseInto(tr.structuredContent, sc, a)) {
                addVal(result, fldStructuredContent, sc, a);
            }
        }
        return finalize(id, mtdToolsCall, stateless, result);
    }

}
