#include "../../redundancy/control_edit.h"
#include <iostream>
using namespace opcbridge::redundancy;
int main() {
 try {
  int checks=0; auto check=[&](bool ok){++checks;if(!ok)throw std::runtime_error("Edit check failed: "+std::to_string(checks));};
  auto config=emptyControlConfiguration();
  Json graph{{"id","pump"},{"name","Pump"},{"nodes",Json::array()},{"edges",Json::array()}};
  config["drafts"].push_back(graph); config["deployed"].push_back(graph);
  auto pair=controlCatalogPair(config,config);
  Json command{{"expected_revisions",{{"peer1",pair["peer1"]["revision"]},{"peer2",pair["peer2"]["revision"]}}},{"component","flow"},{"action","save_draft"},{"definition",graph}};
  command["definition"]["name"]="Edited draft";
  const auto saved=prepareControlEdit(pair,command,123);
  check(saved["configuration"]["drafts"][0]["name"]=="Edited draft");
  check(saved["configuration"]["deployed"][0]["name"]=="Pump");
  check(saved["revision"]==controlRevision(saved["configuration"]));
  check(saved.at("draft_only")==true);
  check(config["drafts"][0]["name"]=="Pump");
  pair=controlCatalogPair(saved["configuration"],saved["configuration"]);
  auto next=command; next["expected_revisions"]={{"peer1",pair["peer1"]["revision"]},{"peer2",pair["peer2"]["revision"]}}; next.erase("definition");next["id"]="pump";next["action"]="deploy";
  const auto deployed=prepareControlEdit(pair,next,456);
  check(deployed["configuration"]["deployed"][0]["name"]=="Edited draft");
  check(deployed["configuration"]["deployed"][0]["deployed_ms"]==456);
  check(deployed.at("draft_only")==false);
  check(!deployed["configuration"]["drafts"][0].contains("deployed_ms"));
  auto save=command; save["action"]="save";
  const auto applied=prepareControlEdit(controlCatalogPair(config,config),save,789);
  check(applied["configuration"]["drafts"][0]["mode"]=="active");
  check(applied["configuration"]["drafts"][0]["enabled"]==true);
  check(applied["configuration"]["deployed"][0]["name"]=="Edited draft");
  check(applied["configuration"]["deployed"][0]["deployed_ms"]==789);
  check(applied["draft_only"]==false);
  save["definition"]["enabled"]=false;
  check(prepareControlEdit(controlCatalogPair(config,config),save,790)["configuration"]["deployed"][0]["enabled"]==false);
  auto rejected=[&](const Json &catalogs,const Json &change){bool failed=false;try{prepareControlEdit(catalogs,change,123);}catch(const std::exception &){failed=true;}check(failed);};
  rejected(pair,command); // old editor snapshot
  auto bad=next;bad["action"]="delete";
  const auto removed=prepareControlEdit(pair,bad,123);
  check(removed["configuration"]["drafts"].empty() && removed["configuration"]["deployed"].empty());
  bad=next;bad["id"]="missing";rejected(pair,bad);
  auto differing=pair;auto other=saved["configuration"];other["drafts"][0]["name"]="Different";differing["peer2"]=controlCatalog(other);bad=next;bad["expected_revisions"]["peer2"]=differing["peer2"]["revision"];rejected(differing,bad);
  bad=next;bad["action"]="disable";const auto disabled=prepareControlEdit(pair,bad,123);
  check(disabled["configuration"]["deployed"].empty() && disabled["configuration"]["drafts"].size()==1);
  pair=controlCatalogPair(disabled["configuration"],disabled["configuration"]);bad["expected_revisions"]={{"peer1",pair["peer1"]["revision"]},{"peer2",pair["peer2"]["revision"]}};bad["action"]="delete";
  check(prepareControlEdit(pair,bad,123)["configuration"]["drafts"].empty());
  bad["component"]="automation";bad["action"]="save";bad.erase("id");bad["definition"]={{"version",2},{"scripts",Json::array({{{"id","s"},{"source","let n=1;"}}})},{"blocks",Json::array()}};
  for (const auto *peer : {"peer1", "peer2"}) pair[peer]=scopedControlCatalog(pair[peer],Json::array({"automation"}));
  bad["expected_revisions"]={{"peer1",pair["peer1"]["revision"]},{"peer2",pair["peer2"]["revision"]}};
  check(prepareControlEdit(pair,bad,123)["configuration"]["automation"]["scripts"].size()==1);
  bad["unexpected"]=true;rejected(pair,bad);
  std::cout<<checks<<" native control edit checks passed\n";
 }catch(const std::exception &error){std::cerr<<error.what()<<'\n';return 1;}
}
