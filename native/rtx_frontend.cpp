// Transform only source text. No player JavaScript, shell, compiler or scripting
// engine is executed here. All required relationships are unique before edits.
#include "rtx_frontend.h"
#include <algorithm>
#include <array>
#include <map>
#include <regex>
#include <stdexcept>
#include <vector>

namespace {
const std::string id = "[A-Za-z_$][A-Za-z0-9_$]{0,127}";
struct Match {
    std::size_t at{}, length{};
    std::vector<std::string> groups;
};
std::vector<Match> Matches(const std::string& source, const std::string& pattern,
        std::string_view anchor, std::size_t before = 512, std::size_t after = 1024) {
    const std::regex expression(pattern, std::regex::ECMAScript | std::regex::optimize);
    std::map<std::size_t,Match> found;
    for (std::size_t pos = 0; (pos = source.find(anchor, pos)) != std::string::npos; pos += anchor.size()) {
        const auto begin = pos > before ? pos-before : 0;
        const auto end = std::min(source.size(), pos+anchor.size()+after);
        const auto a = source.cbegin()+begin, b = source.cbegin()+end;
        for (auto it = std::regex_iterator(a,b,expression); it != std::sregex_iterator(); ++it) {
            const auto& m = *it;
            Match value{begin+static_cast<std::size_t>(m.position()),static_cast<std::size_t>(m.length()),{}};
            for (const auto& group:m) value.groups.push_back(group.str());
            found.emplace(value.at,std::move(value));
        }
    }
    std::vector<Match> result;
    for (auto& [_,value]:found) result.push_back(std::move(value));
    return result;
}
Match One(std::vector<Match> values,const char* name) {
    if(values.size()!=1) throw std::runtime_error(std::string("expected-one:")+name+":"+std::to_string(values.size()));
    return std::move(values.front());
}
std::string Literal(std::string_view value) {
    std::string result;
    for(char c:value) {
        if(std::string_view(R"(\^$.|?*+()[]{})").find(c)!=std::string_view::npos) result+='\\';
        result+=c;
    }
    return result;
}
bool Ident(char c) { return c>='a'&&c<='z'||c>='A'&&c<='Z'||c>='0'&&c<='9'||c=='_'||c=='$'; }
std::string Bind(std::string_view text,const HgRtxBindings& binding) {
    const std::map<std::string_view,std::string_view> names{{"__HG_PREFS__",binding.prefs},
        {"__HG_ELEMENT__",binding.element},{"__HG_DIRECTIVES__",binding.directives},{"__HG_CHECKBOX__",binding.checkbox}};
    std::string result;
    for(std::size_t i=0;i<text.size();) {
        const auto start=i;
        if(text[i]=='\''||text[i]=='"') {
            const char quote=text[i++];
            while(i<text.size()) {const char c=text[i++];if(c=='\\'&&i<text.size()) ++i; else if(c==quote) break;}
            result.append(text.substr(start,i-start));
        } else if(Ident(text[i])) {
            while(i<text.size()&&Ident(text[i])) ++i;
            auto token=text.substr(start,i-start);const auto at=names.find(token);
            result.append(at==names.end()?token:at->second);
        } else result+=text[i++];
    }
    return result;
}
}

bool HgRtxFrontendEntry(const std::string& html,std::string& path,std::size_t& insert,std::string& reason) {
    try {
        if(html.find("hg-vsr-boot")!=std::string::npos) throw std::runtime_error("already-patched-html");
        const std::regex script(R"(<script\b([^>]{0,4096})>\s*</script>)",std::regex::icase);
        const std::regex type(R"((?:^|\s)type\s*=\s*["']module["'])",std::regex::icase);
        const std::regex src(R"((?:^|\s)src\s*=\s*["']([^"']+)["'])",std::regex::icase);
        unsigned count{};
        for(auto it=std::sregex_iterator(html.begin(),html.end(),script);it!=std::sregex_iterator();++it) {
            const auto attributes=(*it)[1].str();std::smatch m;
            if(!std::regex_search(attributes,type)) continue;
            if(!std::regex_search(attributes,m,src)) throw std::runtime_error("missing-module-src");
            path=m[1];if(path.starts_with('/')) path.erase(0,1);
            if(!path.starts_with("assets/")||!path.ends_with(".js")||path.find("..")!=std::string::npos||
                    path.find_first_of("\\:?#")!=std::string::npos) throw std::runtime_error("invalid-module-path");
            insert=static_cast<std::size_t>(it->position());++count;
        }
        if(count!=1) throw std::runtime_error("expected-one-module-entry:"+std::to_string(count));
        return true;
    } catch(const std::exception& error) {reason=error.what();return false;}
}

bool HgRtxFrontendPatch(const std::string& source,const HgRtxRecipe& recipe,std::string& output,
        HgRtxBindings& binding,std::string& reason) {
    output.clear();
    try {
        if(source.find("window.__hgVsr")!=std::string::npos) throw std::runtime_error("already-patched-script");
        const auto defaults=One(Matches(source,"const "+id+"=\\{prefsVersion:"+id+",rate:1,","={prefsVersion:"),"defaults");
        const auto storage=One(Matches(source,"("+id+")=\"hgplayer\\.player\\.prefs\"","=\"hgplayer.player.prefs\""),"storage");
        const auto watch=One(Matches(source,"("+id+")\\(("+id+"),("+id+")=>"+id+"\\("+
            Literal(storage.groups[1])+",JSON\\.stringify\\(\\3\\)\\),\\{deep:!0\\}\\);",
            storage.groups[1]+",JSON.stringify("),"persistence");
        binding.prefs=watch.groups[2];const auto pref=Literal(binding.prefs);
        const auto init=One(Matches(source,"const "+pref+"=("+id+")\\("+id+"\\(\\)\\),"+id+"=\\1\\(",
            "const "+binding.prefs+"="),"reactive-preferences");
        const auto after=One(Matches(source,"\\[\\[("+id+"),("+id+")\\("+pref+"\\)\\.qualityMax\\]\\]\\)\\]\\),",
            "("+binding.prefs+").qualityMax"),"settings-boundary");
        binding.checkbox=after.groups[1];const auto getter=after.groups[2];
        const std::string label=id+"\\("+id+"\\)\\?\\("+id+"\\(\\),"+id+"\\(\"label\","+id+",";
        const std::regex label_regex(label);std::smatch sharpen_match;
        auto begin=source.begin()+after.at+after.length;
        auto end=begin+std::min<std::size_t>(source.end()-begin,2048);
        if(!std::regex_search(begin,end,sharpen_match,label_regex,std::regex_constants::match_continuous)||
                std::string_view(&*begin,static_cast<std::size_t>(end-begin)).find(getter+"("+binding.prefs+").sharpen")==std::string_view::npos)
            throw std::runtime_error("missing-settings-sharpen");
        std::vector<Match> quick;
        for(auto value:Matches(source,label,"("+binding.prefs+").sharpen=")) {
            const auto tail=source.substr(value.at+value.length,500);std::smatch control;
            const std::regex input("^\\[("+id+")\\(("+id+")\\(\"input\",");
            if(std::regex_search(tail,control,input)&&tail.substr(0,240).find(getter+"("+binding.prefs+").sharpen=")!=std::string::npos&&
                    tail.find("[["+binding.checkbox+","+getter+"("+binding.prefs+").sharpen]]")!=std::string::npos) {
                value.groups.push_back(control[1]);value.groups.push_back(control[2]);quick.push_back(std::move(value));
            }
        }
        const auto quick_label=One(std::move(quick),"quick-settings");
        binding.directives=quick_label.groups[1];binding.element=quick_label.groups[2];
        const auto guard_match=One(Matches(source,id+"\\(\\(\\)=>\\{(if\\(!"+id+"\\|\\|"+id+"\\.soft\\.value\\)return\"off\";)",
            ".soft.value)return\"off\";"),"enhancer-guard");
        const auto guard=guard_match.groups[1];
        struct Edit {std::size_t at,length;std::string replacement;};
        std::vector<Edit> edits;
        auto add=[&](std::size_t at,std::string anchor,std::string replacement) {
            if(source.find(anchor)!=at||source.find(anchor,at+1)!=std::string::npos) throw std::runtime_error("ambiguous-edit");
            edits.push_back({at,anchor.size(),std::move(replacement)});
        };
        auto new_defaults=defaults.groups[0];new_defaults.insert(new_defaults.find("rate:1,"),recipe.defaults);
        add(defaults.at,defaults.groups[0],std::move(new_defaults));
        const auto comma=init.groups[0].find(',');
        add(init.at,init.groups[0],init.groups[0].substr(0,comma)+";window.__hgVsr?.bindPrefs?.("+binding.prefs+");const "+init.groups[0].substr(comma+1));
        const auto arrow=watch.groups[0].find("=>"),options=watch.groups[0].find(",{deep:",arrow);
        add(watch.at,watch.groups[0],watch.groups[0].substr(0,arrow)+"=>{"+watch.groups[0].substr(arrow+2,options-arrow-2)+
            ";window.__hgVsr?.prefsChanged?.()},{deep:"+watch.groups[0].substr(options+7));
        auto new_guard=guard;const auto at=new_guard.find(".soft.value)")+11;
        new_guard.insert(at,"||"+binding.prefs+".rtxVsr||"+binding.prefs+".rtxHdr||("+binding.prefs+
            ".rtxDlss&&window.__hgVsr?.hasDlssRuntime?.())||("+binding.prefs+".xessFg&&window.__hgVsr?.hasXessFgRuntime?.())");
        add(guard_match.at+guard_match.groups[0].find(guard),guard,std::move(new_guard));
        const auto settings_anchor=after.groups[0]+sharpen_match[0].str();
        add(after.at,settings_anchor,after.groups[0]+Bind(recipe.settings,binding)+sharpen_match[0].str());
        add(quick_label.at,quick_label.groups[0],Bind(recipe.quick,binding)+quick_label.groups[0]);
        std::sort(edits.begin(),edits.end(),[](const Edit&a,const Edit&b){return a.at<b.at;});
        std::size_t copied{};
        for(const auto& edit:edits) {
            if(edit.at<copied) throw std::runtime_error("overlapping-edits");
            output.append(source,copied,edit.at-copied);output+=edit.replacement;copied=edit.at+edit.length;
        }
        output.append(source,copied,std::string::npos);
        return true;
    } catch(const std::exception& error) {reason=error.what();output.clear();return false;}
}
