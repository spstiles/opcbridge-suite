#include "../../redundancy/control_scope.h"
#include "../../opcbridge/control_feature_scope.h"
#include "../../redundancy/control_participant.h"
#include <iostream>
#include <thread>
#include <sys/wait.h>
using namespace opcbridge::redundancy;
int main(){
 char pattern[]="/tmp/opcbridge-control-scope-XXXXXX"; if(!mkdtemp(pattern))return 1;const fs::path root(pattern);
 try{
 int count=0;auto check=[&](bool ok){++count;if(!ok)throw std::runtime_error("Scope check failed: "+std::to_string(count));};
 const auto path=root/"control-redundancy.json"; ControlFeatureScope state(path);
 check(!state.enabled("flow")&&!state.enabled("automation"));state.enable("flow");check(state.enabled("flow")&&!state.enabled("automation"));
 ControlFeatureScope restarted(path);check(restarted.enabled("flow")&&!restarted.enabled("automation"));
 fs::remove(path);std::this_thread::sleep_for(std::chrono::milliseconds(55));check(state.enabled("flow"));
 const auto child=fork();if(child==0){try{ControlFeatureScope one(path);one.enable("flow");_exit(0);}catch(...){_exit(1);}}
 ControlFeatureScope other(path);other.enable("automation");int status=0;waitpid(child,&status,0);check(WIFEXITED(status)&&WEXITSTATUS(status)==0);
 check(readJson(path).at("flow")==true&&readJson(path).at("automation")==true);
 writeAtomic(path,"invalid");ControlFeatureScope invalid(path);check(invalid.enabled("flow")&&invalid.enabled("automation"));
 auto config=emptyControlConfiguration();config["automation"]["scripts"].push_back({{"id","local"},{"source","let local=1;"}});
 auto scoped=scopedControlConfiguration(config,Json::array({"flow"}));check(scoped["automation"]["scripts"].empty());check(config["automation"]["scripts"].size()==1);
 auto candidate=emptyControlConfiguration();Json plan{{"operation_id","12345678-1234-1234-1234-123456789abc"},{"components",Json::array({"flow"})},{"candidate",candidate},{"candidate_revision",controlRevision(candidate)}};
 std::vector<std::string> calls;
 auto runtime=[&](const std::string &component,const std::string &action){calls.push_back(component+":"+action);return Json{{"fenced",true},{"loaded",{{"drafts",Json::array()},{"deployed",Json::array()}}}};};
 auto hooks=controlParticipantHooks(plan,[&]{return controlCatalog(config);},runtime,[](const auto&,const auto&,const auto&step){return step=="release";});
 check(hooks.read()==candidate);hooks.validate(candidate);hooks.pause(plan["operation_id"]);check(hooks.fenced(plan["operation_id"]));hooks.write(candidate);hooks.reload(candidate);check(hooks.runtimeRevision()==controlRevision(candidate));hooks.release(plan["operation_id"]);
 check(std::none_of(calls.begin(),calls.end(),[](const auto &call){return call.rfind("automation:",0)==0;}));
 fs::remove_all(root);std::cout<<count<<" independent component scope checks passed\n";
 }catch(const std::exception &e){std::cerr<<e.what()<<'\n';fs::remove_all(root);return 1;}
}
