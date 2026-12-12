#pragma once
#include "TranscriptStore.h"
#include "../tools/Tool.h"
#include <functional>
#include <set>
#include <sstream>
#include <chrono>

namespace closecrab {
// The main query thread owns all goal mutations. The network thread can only
// enqueue text. A stored "active" state is a checkpoint, never permission to
// re-run a possibly completed side effect after a crash.
class GoalSession {
    using Json = nlohmann::json;
    using Path = std::filesystem::path;
    std::string id_, root_;
    Json state_ = nullptr;
    std::function<void(const Json&)> notify_;
    std::set<size_t> evidence_;
    int windowProgress_ = 0, lastProgress_ = 0;
    bool checking_ = false;
    std::string lastCommand_;
    // Keep metadata in memory. A command result may only sign off the same
    // project files. Limit the scan to explicitly requested outputs and
    // source/test files actually seen by the goal.
    std::set<Path> watched_;
    Json lastStamp_;
    Json stamp() const {
        Json files=Json::array();
        for(const auto& p:watched_){
            std::error_code ec;
            auto time=std::filesystem::last_write_time(p,ec);
            if(ec){files.push_back(nullptr);continue;}
            auto size=std::filesystem::file_size(p,ec);
            files.push_back({time.time_since_epoch().count(),ec?0:size});
        }
        return files;
    }
    void watch(const std::string& s) {
        if(s.empty()||watched_.size()>=2048)return;
        auto file=std::filesystem::u8path(s);
        auto root=std::filesystem::u8path(root_);
        if(!file.is_absolute())file=root/file;
        std::error_code ec;
        file=std::filesystem::weakly_canonical(file,ec);
        if(ec)return;
        auto rel=file.lexically_relative(std::filesystem::weakly_canonical(root,ec));
        if(!ec&&!rel.empty()&&*rel.begin()!="..")watched_.insert(file);
    }
    Path path() const { return TranscriptStore::dir() / (id_ + ".goal.json"); }
    void save() {
        if (!state_.is_null()) {
            auto target=path(), tmp=target;
            tmp += ".tmp";
            std::filesystem::create_directories(target.parent_path());
            std::ofstream f(tmp,std::ios::binary|std::ios::trunc);
            f << state_.dump(-1,' ',false,Json::error_handler_t::replace);
            f.close();
            if (!f) throw std::runtime_error("Cannot checkpoint goal");
            std::filesystem::rename(tmp,target);
        }
        notify_(state_);
    }
    void status(const std::string& value,const std::string& note) {
        state_["status"]=value;
        state_["note"]=note;
        save();
    }
    static bool validId(const std::string& id) {
        return !id.empty() && id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")==std::string::npos;
    }
    bool check(Json& item) const {
        if (item["kind"]=="test")
            return !lastCommand_.empty() && lastCommand_==item["value"].get<std::string>() && lastStamp_==stamp();
        std::error_code ec;
        const auto base=std::filesystem::weakly_canonical(std::filesystem::u8path(root_),ec);
        if(ec)return false;
        const auto file=std::filesystem::weakly_canonical(base/std::filesystem::u8path(item.at("path").get<std::string>()),ec);
        if(ec)return false;
        const auto relative=file.lexically_relative(base);
        if(relative.empty()||*relative.begin()==".." || !std::filesystem::is_regular_file(file,ec))return false;
        auto size=std::filesystem::file_size(file,ec);
        if(ec || !size)return false;
        item["bytes"]=size;
        if(item["kind"]=="file")return true;
        if(size>16*1024*1024)return false;
        std::ifstream f(file,std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(f)),{});
        return content.find(item.at("value").get<std::string>())!=std::string::npos;
    }
    std::string requirements() const {
        std::string text="Goal: "+state_.at("objective").get<std::string>();
        for(const auto& c:state_.at("checks")){
            if(c["kind"]=="test") text+="\nRun this exact foreground Bash command after editing: "+c.at("value").get<std::string>();
            else {
                text+="\nRequired nonempty file: "+c.at("path").get<std::string>();
                if(c["kind"]=="contains")text+=" containing: "+c.at("value").get<std::string>();
            }
        }
        return text+"\nVerify the outcome with tools. Report evidence or the specific blocker. Do not repeat completed side effects.";
    }
    void invalidate() {
        lastCommand_.clear();
        for(auto& c:state_["checks"]) { c.erase("passed"); c.erase("bytes"); }
    }
public:
    GoalSession(std::string root,std::function<void(const Json&)> notify):root_(std::move(root)),notify_(std::move(notify)){}
    bool active() const { return state_.is_object() && state_.value("status","")=="active"; }
    void select(const std::string& id) {
        if(id==id_)return;
        id_=id; state_=nullptr; watched_.clear(); lastCommand_.clear();
        if(!validId(id))return;
        std::ifstream f(path(),std::ios::binary);
        if(f){
            auto s=Json::parse(f,nullptr,false);
            if(s.is_object() && s.value("id","")==id && s.contains("checks") && s["checks"].is_array()){
                state_=std::move(s);
                if(active()){
                    invalidate();
                    state_["status"]="paused";
                    state_["note"]="Interrupted. Inspect previous results before resuming.";
                }
            }
        }
        notify_(state_);
    }
    std::string command(const std::string& args,const std::function<void(const std::string&)>& print) {
        if(!validId(id_))throw std::runtime_error("Select a valid session first.");
        if(args.empty()||args=="status"){
            print(state_.is_null() ? "Usage: /goal <objective> | pause | resume | accept | clear\n" : state_.dump(2)+"\n");
            return {};
        }
        if(args=="clear"){
            std::filesystem::remove(path());
            state_=nullptr; save(); return {};
        }
        if(args=="resolve"){
            if(!state_.is_object()||!state_.contains("pending"))throw std::runtime_error("No interrupted operation.");
            auto op=state_["pending"];op["result"]="user_checked";
            state_["operations"].push_back(op);
            state_.erase("pending");
            state_["manual"]=true;
            status("paused","Previous operation checked. Resume when ready.");
            return {};
        }
        if(state_.is_object()&&state_.contains("pending"))
            throw std::runtime_error("Check the interrupted operation first. Use /goal resolve after checking.");
        if(args=="resume"||args=="pause"||args=="accept"){
            if(state_.is_null())throw std::runtime_error("No goal to manage.");
            if(args=="pause"){if(state_["status"]!="complete")status("paused","Paused by user");return {};}
            if(args=="accept"){
                if(state_["status"]!="review")throw std::runtime_error("Only pending manual review can be accepted.");
                for(auto& c:state_["checks"]) {
                    if(!check(c)){
                        c["passed"]=false;
                        status("blocked","Evidence changed or expired. Verify again.");
                        return {};
                    }
                }
                status("complete","Accepted by user");return {};
            }
            if(state_["status"]=="complete")throw std::runtime_error("Goal already complete.");
            if(state_["calls"].get<int>()>=state_["limit"].get<int>() ||
                state_["tokens"].get<int64_t>()>=state_["tokenBudget"].get<int64_t>())
                throw std::runtime_error("Budget exhausted. Start a new goal with a new budget.");
            state_["idle"]=0;
        } else {
            auto spec=args.front()=='{' ? Json::parse(args) : Json{{"objective",args}};
            auto objective=spec.value("objective","");
            if(objective.empty()||objective.size()>32768)throw std::runtime_error("Invalid goal objective.");
            auto checks=spec.value("checks",Json::array());
            if(!checks.is_array()||checks.size()>16)throw std::runtime_error("Use up to 16 checks.");
            int tests=0;
            Json clean=Json::array();
            for(const auto& row:checks){
                auto kind=row.value("kind",""), file=row.value("path",""), value=row.value("value","");
                if(kind=="test"){
                    if(++tests>1||value.empty())throw std::runtime_error("Use one foreground verification command.");
                } else if((kind!="file"&&kind!="contains") || file.empty() ||
                        std::filesystem::u8path(file).is_absolute() || file.find("..")!=std::string::npos ||
                        (kind=="contains"&&value.empty()))throw std::runtime_error("Invalid project file check.");
                clean.push_back({{"kind",kind},{"path",file},{"value",value}});
            }
            auto limit=spec.value("limit",100);
            auto budget=spec.value("tokenBudget",500000);
            if(limit<1||limit>500||budget<1||budget>10000000)throw std::runtime_error("Goal budget out of range.");
            state_={{"id",id_},{"objective",objective},{"checks",clean},{"calls",0},{"limit",limit},{"tokens",0},
                    {"tokenBudget",budget},{"idle",0},{"revision",1},{"progress",0},{"history",Json::array()}};
        }
        invalidate(); checking_=false; evidence_.clear();watched_.clear();
        for(const auto& c:state_["checks"])if(c["kind"]!="test")watch(c.value("path",""));
        windowProgress_=lastProgress_=state_.at("progress").get<int>();
        status("active","Working");
        return requirements();
    }
    void add(const std::string& text) {
        if(!active())return;
        state_["objective"]=state_["objective"].get<std::string>()+"\n"+text;
        state_["revision"]=state_["revision"].get<int>()+1;
        state_["manual"]=true;
        invalidate(); checking_=false;
        save();
    }
    bool next() {
        if(!active())return true;
        if(state_.at("calls").get<int>()>=state_.at("limit").get<int>() ||
           state_.at("tokens").get<int64_t>()>=state_.at("tokenBudget").get<int64_t>()){
            status("budget","Budget reached");return false;
        }
        state_["calls"]=state_["calls"].get<int>()+1;
        save(); return true;
    }
    void usage(int64_t tokens) {
        if(!active())return;
        state_["tokens"]=state_["tokens"].get<int64_t>()+tokens;
        save();
    }
    // Checkpoint after approval, before dispatch. A crash leaves "pending"
    // even if the external system already performed the operation.
    bool beginOperation(const std::string& name,const std::string& requestId){
        if(!active())return true;
        if(state_.contains("pending"))return false;
        if(!requestId.empty())for(const auto& op:state_["operations"])
            if(op.value("requestId","")==requestId)return false;
        invalidate();
        state_["pending"]={{"tool",name},{"requestId",requestId},{"call",state_["calls"]}};
        save();
        return true;
    }
    void tool(const std::string& name,const Json& input,const ToolResult& r,bool readOnly){
        if(!active())return;
        if(state_.contains("pending")){
            Json op=state_["pending"];
            op["result"]=r.success?"ok":"failed";
            state_["operations"].push_back(op);state_.erase("pending");
        }
        if(!readOnly || name=="Bash")invalidate();
        if(input.is_object()&&input.contains("file_path")&&input["file_path"].is_string())
            watch(input["file_path"].get<std::string>());
        if(name=="Bash" && r.success && r.data.is_object() && r.data.value("exitCode",-1)==0)
            {lastCommand_=input.value("command","");lastStamp_=stamp();}
        if(r.success && evidence_.insert(std::hash<std::string>{}(name+input.dump()+r.content)).second)
            state_["progress"]=state_.at("progress").get<int>()+1;
        state_["lastTool"]=name;
        state_["toolOK"]=r.success;
        if(name=="Bash"&&r.data.is_object()){
            auto& h=state_["history"];
            h.push_back({{"call",state_["calls"]},{"exitCode",r.data.value("exitCode",-1)},{"ok",r.success}});
            if(h.size()>12)h.erase(h.begin());
        }
        save();
    }
    bool renew() {
        if(!active())return false;
        int progress=state_["progress"].get<int>();
        if(progress<=windowProgress_)return false;
        windowProgress_=progress;
        return true;
    }
    std::string evaluate() {
        if(!active())return {};
        auto& checks=state_.at("checks");
        bool passed=!checks.empty();
        std::string failed;
        for(auto& c:checks){
            bool ok=check(c);
            c["passed"]=ok;
            if(!ok){passed=false;failed+="\nFailed: "+c.dump();}
        }
        if(passed || (checks.empty() && checking_)){
            if(checks.empty()||state_.value("manual",false))status("review","Review the result before accepting");
            else status("complete","All requested checks passed");
            return {};
        }
        int progress=state_["progress"].get<int>();
        int idle=progress>lastProgress_?0:state_["idle"].get<int>()+1;
        lastProgress_=progress;
        state_["idle"]=idle;
        if(idle>=3){status("blocked","No new verified progress");return {};}
        checking_=true;
        status("active","Checking evidence");
        return "[Automatic verification] "+requirements()+failed;
    }
    void stop(bool cancelled) {
        if(active()) status(cancelled?"paused":"blocked",cancelled?"Paused by user":"Review the last error before resuming");
    }
};
}
