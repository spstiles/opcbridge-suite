#include "../../redundancy/control_references.h"
#include <iostream>
using namespace opcbridge::redundancy;
int main() {
 try {
  int checks=0;
  auto check=[&](bool value) { ++checks; if (!value) throw std::runtime_error("Reference check failed: " + std::to_string(checks)); };
  auto configuration=emptyControlConfiguration();
  configuration["automation"]["scripts"].push_back({{"id","s"},{"name","Control"},{"source","setTag('PLC','Out', tag('PLC','In')); // tag('junk','ignored')"}});
  Json flow{{"id","f"},{"name","Pump"},{"nodes",Json::array({{{"id","n"},{"type","opc_tag_input"},{"config",{{"connection_id","old"},{"tag_name","In"},{"label","old"}}}}})},{"edges",Json::array()}};
  configuration["drafts"].push_back(flow); configuration["deployed"].push_back(flow);
  Json workspace{{"connections",Json::array({{{"id","new"},{"name","PLC"},{"driver","ab_eip"}}})},{"tags",Json::array({{{"connection_id","new"},{"name","In"}},{{"connection_id","new"},{"name","Out"}}})}};
  auto report=controlReferenceReport(configuration,workspace); check(report["issues"].size()==2);
  const auto catalogs=controlCatalogPair(configuration,emptyControlConfiguration());
  Json proposal{{"expected_revisions",{{"peer1",catalogs["peer1"]["revision"]},{"peer2",catalogs["peer2"]["revision"]}}},
    {"automation_settings_peer","peer1"},{"scripts",Json::array({{{"target_id","s"},{"source",{{"peer","peer1"},{"id","s"}}}}})},
    {"blocks",Json::array()},{"flows",Json::array({{{"target_id","f"},{"draft",{{"peer","peer1"},{"id","f"}}},{"deployed",{{"peer","peer1"},{"id","f"}}}}})},
    {"flow_connection_mappings",Json::array({{{"section","drafts"},{"item_id","f"},{"node_id","n"},{"connection_id","new"}},
      {{"section","deployed"},{"item_id","f"},{"node_id","n"},{"connection_id","new"}}})}};
  const auto prepared=prepareMappedControlCollection(catalogs,proposal);
  auto mapped=prepared.at("configuration");
  check(prepared.at("revision")==controlRevision(mapped));
  check(controlReferenceReport(mapped,workspace).at("complete"));
  check(mapped["drafts"][0]["nodes"][0]["config"]["label"]=="old");
  check(configuration["drafts"][0]["nodes"][0]["config"]["connection_id"]=="old");
  check(mapped["automation"]==configuration["automation"]);
  workspace["tags"].erase(1); report=controlReferenceReport(mapped,workspace);
  check(report["issues"].size()==1 && report["issues"][0]["tag"]=="Out");
  mapped["automation"]["scripts"][0]["source"]="setTag(connection, name, 1);";
  check(controlReferenceReport(mapped,workspace)["issues"][0]["problem"]=="manual_code_review");
  const auto deps=automation_read_dependencies("setTag('PLC','Out',tag('PLC','In')); hasTag('PLC','Found');");
  check(deps.references.size()==3 && deps.writes.size()==1 && deps.reads.size()==1);
  auto ambiguous = workspace;
  ambiguous["connections"].push_back({{"id","second"},{"name","PLC"},{"driver","mqtt"}});
  mapped["automation"]["scripts"][0]["source"]="tag('PLC','In');";
  check(controlReferenceReport(mapped,ambiguous)["issues"][0]["problem"]=="ambiguous_connection");
  mapped["drafts"][0]["nodes"][0]["type"]="mqtt_publish";
  const auto mqttReport=controlReferenceReport(mapped,workspace);
  check(mqttReport["issues"][0]["problem"]=="wrong_connection_type");
  bool rejected=false;
  try { auto bad=proposal; bad["flow_connection_mappings"][0]["connection_id"]=false; prepareMappedControlCollection(catalogs,bad); } catch(const std::exception &) { rejected=true; }
  check(rejected);
  auto rejectedChoice = [&](Json bad) { bool failed=false; try { prepareMappedControlCollection(catalogs,bad); } catch(const std::exception &) { failed=true; } check(failed); };
  auto bad=proposal; bad["flow_connection_mappings"].push_back(bad["flow_connection_mappings"][0]); rejectedChoice(bad);
  bad=proposal; bad["flow_connection_mappings"][0]["node_id"]="missing"; rejectedChoice(bad);
  bad=proposal; bad["flow_connection_mappings"][0]["section"]="scripts"; rejectedChoice(bad);
  auto independent=proposal; independent["flow_connection_mappings"].erase(1);
  const auto oneVersion=prepareMappedControlCollection(catalogs,independent).at("configuration");
  check(oneVersion["drafts"][0]["nodes"][0]["config"]["connection_id"]=="new");
  check(oneVersion["deployed"][0]["nodes"][0]["config"]["connection_id"]=="old");
  auto code=emptyControlConfiguration();
  code["automation"]["scripts"].push_back({{"id","dynamic"},{"name","Dynamic"},{"source","setTag(connection,name,1);"}});
  const auto codeIssue=controlReferenceReport(code,workspace)["issues"][0];
  Json review{{"section",codeIssue["section"]},{"item_id",codeIssue["item_id"]},{"location",codeIssue["location"]},{"source_revision",codeIssue["source_revision"]},{"workspace_revision",codeIssue["workspace_revision"]}};
  check(reviewedControlReferenceReport(code,workspace,Json::array({review}))["complete"]);
  check(!reviewedControlReferenceReport(code,workspace,Json::array())["complete"].get<bool>());
  auto invalidReview=[&](const Json &config,const Json &reviews) { bool failed=false; try { reviewedControlReferenceReport(config,workspace,reviews); } catch(const std::exception &) {failed=true;} check(failed); };
  invalidReview(code,Json::array({review,review}));
  auto staleWorkspace=review; staleWorkspace["workspace_revision"]=std::string(64,'0'); invalidReview(code,Json::array({staleWorkspace}));
  auto editedCode=code; editedCode["automation"]["scripts"][0]["source"]="setTag(otherConnection,name,1);";
  invalidReview(editedCode,Json::array({review}));
  auto settingsChanged=code; settingsChanged["automation"]["custom_setting"]="changed"; invalidReview(settingsChanged,Json::array({review}));
  auto mixedCode=code; mixedCode["automation"]["scripts"][0]["source"]="setTag(connection,name,tag('PLC','Missing'));";
  const auto mixedIssues=controlReferenceReport(mixedCode,workspace)["issues"];
  auto mixedReview=review; mixedReview["source_revision"]=mixedIssues.back()["source_revision"];
  const auto mixedReport=reviewedControlReferenceReport(mixedCode,workspace,Json::array({mixedReview}));
  check(!mixedReport["complete"].get<bool>() && mixedReport["issues"].size()==1 && mixedReport["issues"][0]["problem"]=="missing_tag");
  auto runtimeCode=code; runtimeCode["automation"]["scripts"][0]["source"]="tag('_system','Redundancy/ActiveNode');";
  const auto runtimeIssue=controlReferenceReport(runtimeCode,workspace)["issues"][0];
  auto runtimeReview=review; runtimeReview["source_revision"]=runtimeIssue["source_revision"];
  check(runtimeIssue["problem"]=="runtime_reference_review");
  check(reviewedControlReferenceReport(runtimeCode,workspace,Json::array({runtimeReview}))["complete"]);
  check(code["automation"]["scripts"][0]["source"]=="setTag(connection,name,1);");
  auto unfinished=emptyControlConfiguration(); unfinished["drafts"].push_back(flow);
  unfinished["drafts"][0]["nodes"][0]["config"]["connection_id"]="not-yet-selected";
  check(!controlReferenceReport(unfinished,workspace).at("complete").get<bool>());
  check(controlReferenceReport(unfinished,workspace,false).at("complete").get<bool>());
  unfinished["deployed"]=unfinished["drafts"];
  check(!controlReferenceReport(unfinished,workspace,false).at("complete").get<bool>());
  auto memory=emptyControlConfiguration();memory["deployed"].push_back(flow);
  memory["deployed"][0]["nodes"][0]["config"]={{"connection_id","_memory"},{"tag_name","Output"}};
  auto withMemory=workspace;withMemory["tags"].push_back({{"connection_id","_memory"},{"name","Output"}});
  check(controlReferenceReport(memory,withMemory).at("complete").get<bool>());
  memory["deployed"][0]["nodes"][0]["config"]["tag_name"]="Missing";
  check(!controlReferenceReport(memory,withMemory).at("complete").get<bool>());
  memory["deployed"][0]["nodes"][0]["config"]={{"connection_id","_system"},{"tag_name","Redundancy/ActiveNode"}};
  check(controlReferenceReport(memory,withMemory).at("complete").get<bool>()); // Actual names are proven by core runtime validation.
  memory["deployed"][0]["nodes"][0]["type"]="opc_tag_write";
  check(controlReferenceReport(memory,withMemory)["issues"][0]["problem"]=="system_tags_read_only");
  std::cout << checks << " native control reference checks passed\n";
 } catch(const std::exception &error) { std::cerr << error.what()<<'\n'; return 1; }
}
