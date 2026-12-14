#include "server/initialized_app_record.hpp"
#include "nvr/names.hpp"

#include <fstream>
#include <iostream>
#include <iterator>

namespace {
using namespace neura;
using Record=server::InitializedAppRecord;
using Run=server::RequestExecution;
using Mode=Record::Mode;

void check(bool good,const char* text) { if (!good) throw std::runtime_error(text); }
void refuses(auto&& attempt,std::string_view expected) {
    try { attempt(); }
    catch (const std::exception& e) {
        if (std::string_view(e.what()).find(expected)!=std::string_view::npos) return;
        throw;
    }
    throw std::runtime_error("record checkpoint accepted a disallowed artifact/policy");
}
std::vector<std::uint8_t> load(const char* path) {
    std::ifstream file(path,std::ios::binary);
    check(bool(file),"could not read exact SDK artifact");
    return {std::istreambuf_iterator<char>(file),{}};
}
Record::Identity prove(const auto& app,const auto& donor,std::int64_t config=400,bool tree=false) {
    const auto image=nvr::load(donor);
    const auto names=nvr::decode_names(image);
    check(names && std::ranges::count(names->functions,"startup_record")==1,"no pinned fixture donor");
    const auto ordinal=static_cast<std::uint32_t>(
        std::ranges::find(names->functions,"startup_record")-names->functions.begin());
    const auto type=image.types[image.functions[ordinal].result_type];
    check(type.kind==nvr::TypeKind::Object,"fixture compiled without actual object result");
    Record::Identity identity{Record::digest(app),Record::digest(donor),ordinal,type.reference,config,1};
    if (tree) {
        const auto leaf=image.types[image.layouts[type.reference].fields.at(0)];
        check(leaf.kind==nvr::TypeKind::Object,"fixture did not compile a typed owned leaf");
        identity.shape=Record::Shape::OwnedLeaf;
        identity.leaf_layout=leaf.reference;
    }
    return identity;
}
std::shared_ptr<server::BodylessAppExchange> exchange(std::string_view target) {
    nvm::ServerRequest request;
    request.method="GET";
    request.scheme="http";
    request.target="/?"+std::string(target);
    return std::make_shared<server::BodylessAppExchange>(std::move(request),512,512);
}

void compile_semantics(const Record& record,const Record::Identity& pins,bool cached) {
    auto dispatcher=std::make_shared<Run::Dispatch>(2,nvm::ResourceBudget(nvm::ResourceBudget::unlimited()));
    struct Job {
        std::shared_ptr<server::BodylessAppExchange> exchange;
        Run::Dispatch::Id id;
        std::optional<nvm::Event> event;
        unsigned turns=0;
    };
    std::array<Job,3> jobs{};
    const std::array<std::string_view,3> queries{"first","peer","later"};
    const auto post=[&](unsigned i){
        auto& j=jobs[i];
        j.exchange=exchange(queries[i]);
        auto vm=record.make_request(pins,j.exchange,{8,200'000,65'536},[&j](auto e){j.event=std::move(e);});
        j.id=dispatcher->admit(vm);
        check(bool(j.id),"independent SDK request not admitted");
    };
    const auto run=[&] {
        return dispatcher->run_one([&](Run& request,const auto& token,bool cancelled){
            const auto j=std::ranges::find_if(jobs,[&](const auto& owner){return owner.id==token.id;});
            check(j!=jobs.end(),"request-local App continuation lost identity");
            ++j->turns;
            return request.step(token,cancelled,dispatcher);
        });
    };
    auto left=pins.config-8'589'934'592LL;
    const auto right=pins.config+8'589'934'592LL;
    for (std::int64_t i=0;i<pins.config;++i) left+=(i+pins.config)%97;
    const auto finish=[&](unsigned i) {
        auto& j=jobs[i];
        for (unsigned at=0;at<25'000 && !j.event;++at)
            check(run(),"independent request had no runnable continuation");
        check(j.event && j.event->kind==nvm::Event::Kind::Completed && !j.event->status,
              "ordinary App lifecycle failed");
        const auto response=j.exchange->take_response();
        const auto delta=static_cast<std::int64_t>(10*(i+1));
        const bool tree=pins.shape==Record::Shape::OwnedLeaf;
        const auto before=tree ? std::to_string(3*pins.config)+":" : std::string{};
        const auto after=tree ? std::to_string(3*pins.config+delta)+":" : std::string{};
        const auto text=std::string(queries[i])+":1:"+(cached?"0:":"1:")+before+
            std::to_string(left)+":"+std::to_string(right)+":"+after+
            std::to_string(left+delta)+":"+std::to_string(right-delta);
        check(response && response->status==200 && response->body==text,
              "cold/cached object differed, ambient startup skipped, or mutable fields leaked");
    };
    post(0);
    post(1);
    check(run() && run() && jobs[0].turns && jobs[1].turns && !jobs[0].event && !jobs[1].event,
          "SDK App request executions did not overlap");
    finish(0);
    finish(1);
    post(2);
    finish(2);
    check(!run(),"obsolete clone continuation retained after retirement");
}
} // namespace

int main(int argc,char** argv) {
    try {
        if (argc==6 && std::string_view(argv[1])=="--owned-tree") {
            const auto app=load(argv[2]),donor=load(argv[3]),ambient=load(argv[4]),extra=load(argv[5]);
            const auto pins=prove(app,donor,400,true);
            const auto cold=Record::prepare(Mode::ExplicitCold,pins,app,donor);
            const auto cached=Record::prepare(Mode::ExplicitCapture,pins,app,donor);
            check(!cold.captured() && cached.captured(),"tree did not exercise both cold and actual captured paths");
            compile_semantics(cold,pins,false);
            compile_semantics(cached,pins,true);
            auto wrong=pins;
            wrong.leaf_layout=pins.layout;
            refuses([&]{(void)Record::prepare(Mode::ExplicitCapture,wrong,app,donor);},"exact plain owned-leaf");
            refuses([&]{(void)cached.make_request(wrong,exchange("stale-leaf"),{8,200'000,65'536},[](auto){});},
                    "stale record checkpoint");
            auto pair=pins;
            pair.shape=Record::Shape::Pair;
            pair.leaf_layout=nvr::absent;
            refuses([&]{(void)Record::prepare(Mode::ExplicitCold,pair,app,donor);},"one isolated typed binding");
            const auto effect=prove(app,ambient,400,true);
            refuses([&]{(void)Record::prepare(Mode::ExplicitCapture,effect,app,ambient);},"external or nonlocal state");
            refuses([&]{(void)Record::prepare(Mode::ExplicitCold,effect,app,ambient);},"external or nonlocal state");
            const auto repeated=prove(app,extra,400,true);
            refuses([&]{(void)Record::prepare(Mode::ExplicitCapture,repeated,app,extra);},"exactly one owned leaf");
            refuses([&]{(void)server::BodylessAppExchange::providers(nvr::load(app),exchange("ordinary"));},
                    "unsupported bodyless App provider");
            std::cout << "actual SDK owned-leaf checkpoint: fresh root+leaf per App, local alias preserved, foreign and extra graph denied\n";
            return 0;
        }
        check(argc==7,"expected real SDK App, pure donor, and ambient, reference, inherited, extra-object donors");
        const auto app=load(argv[1]),donor=load(argv[2]);
        const auto pins=prove(app,donor);
        const auto cold=Record::prepare(Mode::ExplicitCold,pins,app,donor);
        const auto captured=Record::prepare(Mode::ExplicitCapture,pins,app,donor);
        check(!cold.captured() && captured.captured(),"test did not use two real startup paths");
        compile_semantics(cold,pins,false);
        compile_semantics(captured,pins,true);
        for (int i=0;i<8;++i) {
            auto stale=pins;
            if (i==0) ++stale.config_epoch;
            if (i==1) ++stale.config;
            if (i==2) stale.application[0]^=1;
            if (i==3) stale.initializer[0]^=1;
            if (i==4) ++stale.function;
            if (i==5) ++stale.layout;
            if (i==6) ++stale.schema_revision;
            if (i==7) ++stale.evaluator_revision;
            const auto invalid=[&](const Record& object){
                (void)object.make_request(stale,exchange("stale"),{8,200'000,65'536},[](auto){});
            };
            refuses([&]{invalid(captured);},"stale record checkpoint");
            refuses([&]{invalid(cold);},"stale record checkpoint");
            if (i==2 || i==3)
                refuses([&]{(void)Record::prepare(Mode::ExplicitCold,stale,app,donor);},"approved pin");
        }
        refuses([&]{(void)Record::prepare(Mode::Disabled,pins,app,donor);},"policy/version");
        for (int i=3;i!=argc;++i) {
            const auto negative=load(argv[i]);
            const auto pinned=prove(app,negative);
            const std::string_view why=i==3?"external or nonlocal state":i==4 || i==5?"plain two-i64 layout":
                                        "exactly one fully initialized object";
            refuses([&]{(void)Record::prepare(Mode::ExplicitCapture,pinned,app,negative);},why);
            if (i!=6) refuses([&]{(void)Record::prepare(Mode::ExplicitCold,pinned,app,negative);},why);
        }

        // Same exact media and approved config ID, but App asks for 400
        // while this alternate authority grants 401. It must trap, never
        // take the reserved authorized-cold miss branch.
        const auto changed=prove(app,donor,401);
        const auto wrong=Record::prepare(Mode::ExplicitCold,changed,app,donor);
        auto route=exchange("authority");
        auto dispatcher=std::make_shared<Run::Dispatch>(1,nvm::ResourceBudget(nvm::ResourceBudget::unlimited()));
        std::optional<nvm::Event> bad;
        auto run=wrong.make_request(changed,route,{8,200'000,65'536},[&](auto e){bad=std::move(e);});
        check(bool(dispatcher->admit(run)),"fixture could not exercise App authority mismatch");
        while (dispatcher->run_one([&](Run& vm,auto token,bool cancelled){return vm.step(token,cancelled,dispatcher);})) {}
        check(bad && bad->kind==nvm::Event::Kind::Trapped && !route->take_response(),
              "invalid config authority bypassed refusal using a cold branch");

        refuses([&]{(void)server::BodylessAppExchange::providers(nvr::load(app),exchange("ordinary"));},
                "unsupported bodyless App provider");
        std::cout << "actual SDK donor object checkpoint; cold and cached independent fresh App heaps; stale and effectful states denied\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
