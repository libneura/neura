#include "nvm/concurrent_edge_cards.hpp"
#include "nvm/heap.hpp"
#include "nvm/rolling_final_mark.hpp"

#include <array>
#include <chrono>
#include <exception>
#include <iostream>
#include <latch>
#include <random>
#include <string>
#include <thread>

namespace {
using Index = neura::nvm::detail::ConcurrentEdgeCards;
using Id = Index::Id;
using Mark = Index::Mark;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
void expect(Index::Result& result, std::vector<Id> want) {
    std::ranges::sort(result.reachable);
    std::ranges::sort(want);
    check(result.reachable == want, "concurrent mark disagrees with beginning-of-epoch graph");
}
void finish_on_worker(const Index::Ticket& job, std::size_t size) {
    while (job->step(size) == Mark::Pending) {}
}

// The helper reads root and then parks outside the index. The real authority
// mutates one as-yet-unread descendant twice and retires another. A full
// snapshot taken by the helper after the handshake would give the wrong set.
void mutation_during_mark() {
    Index graph(8);
    for (Id id = 1; id <= 5; ++id) check(graph.publish({}) == id, "could not publish card");
    check(graph.replace(1, std::array<Id, 1>{2}) && graph.replace(2, std::array<Id, 1>{3}) &&
          graph.replace(3, std::array<Id, 2>{4, 1}) && graph.retire(5), "could not seed graph");
    const std::array<Id, 4> roots{1, 0, 1, 5};
    auto job = graph.begin(roots);
    check(job && !graph.begin(roots) && !graph.finish(job), "overlapping or incomplete epoch accepted");
    std::latch first_scan(1), edited(1);
    Mark initial = Mark::Cancelled, after = Mark::Cancelled;
    std::jthread marker([&] {
        initial = job->step(1);
        first_scan.count_down();
        edited.wait();
        while ((after = job->step(1)) == Mark::Pending) {}
    });
    first_scan.wait();
    auto published = graph.publish({});
    bool saved_new=true,saved_original=false,saved_again=true;
    const bool new_write=published && graph.replace(*published,{},&saved_new);
    const bool rewired = published && graph.replace(2, std::array<Id, 1>{*published},&saved_original);
    const bool rewired_again = graph.replace(2, {},&saved_again);
    const bool retired = graph.retire(3);
    edited.count_down();
    marker.join();
    check(initial == Mark::Pending && after == Mark::Complete && rewired && rewired_again && retired &&
          new_write && !saved_new && saved_original && !saved_again,
          "copied-row receipt did not distinguish pre-cut, repeat and post-cut writes");
    auto first = graph.finish(job);
    check(first && first->rows_read == 5 && first->retained_before_images == 2, "epoch copied more than its changed old cards");
    expect(*first, {1, 2, 3, 4});
    check(!graph.finish(job) && job->step(7) == Mark::Complete, "epoch result was consumed twice");

    auto following = graph.begin(std::array<Id, 3>{1, 3, *published});
    std::jthread next(finish_on_worker, following, 2);
    next.join();
    auto second = graph.finish(following);
    check(second && second->retained_before_images == 0, "old snapshots leaked across epoch reuse");
    expect(*second, {1, 2, *published});
}

void retire_an_already_saved_row() {
    Index graph(3);
    check(graph.publish({})==1 && graph.publish(std::array<Id,1>{1})==2,"retirement setup");
    const auto old=graph.begin(std::array<Id,1>{2});
    check(old && old->step(1)==Mark::Pending,"old rooted row not active");
    bool saved=false,original=false,postcut=true;
    const auto later=graph.publish({});
    check(later && graph.replace(2,{},&saved) && saved &&
          graph.retire(2,&original) && original &&
          graph.retire(*later,&postcut) && !postcut,"retire lost old ownership or admitted post-cut row");
    std::jthread helper(finish_on_worker,old,1);
    helper.join();
    auto result=graph.finish(old);
    check(result && result->retained_before_images==1,"retirement copied an already saved row again");
    expect(*result,{1,2});
}

void exact_current_cut() {
    Index graph(8), other(8);
    for (auto* index:{&graph,&other}) {
        check(index->publish({})==1 && index->publish(std::array<Id,1>{1})==2 &&
              index->publish({})==3,"current cut setup failed");
    }
    const std::array<Id,2> roots{2,3};
    auto old=graph.begin(roots);
    auto foreign=other.begin(roots);
    check(old && foreign && graph.still_current(old,roots) && !graph.finish_current(old,roots) &&
          !graph.still_current(foreign,roots),"incomplete or foreign cut acquired current authority");
    std::jthread helper(finish_on_worker,old,1);
    helper.join();
    check(!graph.finish_current(old,std::array<Id,1>{2}),"omitted root still authorized the current cut");
    const auto exact=graph.finish_current(old,std::array<Id,5>{3,0,2,2,3});
    check(exact && exact->epoch()>0 && exact->revision()>0 && exact->exact().reachable.size()==3 &&
          !graph.finish_current(old,roots),"normalized roots failed or cut consumed twice");

    for (unsigned mutation=0;mutation<3;++mutation) {
        auto cut=graph.begin(roots);
        check(cut && graph.still_current(cut,roots),"new exact cut not admitted");
        finish_on_worker(cut,2);
        if (mutation==0) check(graph.replace(2,std::array<Id,1>{1}),"equal rewrite could not commit");
        if (mutation==1) check(bool(graph.publish({})),"new frontier could not publish");
        if (mutation==2) check(graph.retire(3),"rooted row could not retire");
        check(!graph.still_current(cut,roots) && !graph.finish_current(cut,roots),
              "old comparison became current authority after a real revision");
        auto historical=graph.finish(cut);
        check(historical.has_value(),"revoked current certificate destroyed historical witness");
        expect(*historical,{1,2,3});
    }
}

void serial_verified_physical_installation() {
    using Heap=neura::nvm::Heap;
    Heap heap;
    const auto root=heap.create_object(0,1),stale=heap.create_object(0,0),
               leaf=heap.create_object(0,0),dead=heap.create_object(0,0);
    heap.free(stale);
    heap.set_field(heap.find(root),0,leaf);
    heap.mark(heap.find(root));
    heap.mark(heap.find(leaf));
    const auto exact=std::array<Id,2>{static_cast<Id>(root),static_cast<Id>(leaf)};
    const auto unchanged=[&] {
        return heap.find(root) && heap.find(leaf) && heap.find(dead) && !heap.find(stale) &&
               heap.marked(heap.find(root)) && heap.marked(heap.find(leaf)) && !heap.marked(heap.find(dead));
    };
    const auto expect_refusal=[&](auto plan,std::uint64_t frontier) {
        check(!heap.reinstall_serial_verified_cut(frontier,plan) && unchanged(),
              "invalid adoption touched part of the authoritative mask");
    };
    auto corrupt=exact;
    corrupt[1]=exact[0]; // Duplicate.
    expect_refusal(corrupt,heap.last_handle());
    corrupt[1]=static_cast<Id>(stale); // Tombstone.
    expect_refusal(corrupt,heap.last_handle());
    corrupt[1]=static_cast<Id>(dead); // Existing, but not marked.
    expect_refusal(corrupt,heap.last_handle());
    corrupt[1]=static_cast<Id>(heap.last_handle()+1); // Unissued.
    expect_refusal(corrupt,heap.last_handle());
    corrupt[1]=0;
    expect_refusal(corrupt,heap.last_handle());
    corrupt={exact[1],exact[0]};
    expect_refusal(corrupt,heap.last_handle());
    expect_refusal(std::span(exact).first(1),heap.last_handle()); // Missing final live mark.
    expect_refusal(exact,heap.last_handle()-1); // Obsolete physical frontier.
    const auto earlier_frontier=heap.last_handle();
    const auto successor=heap.create_object(0,0); // Real post-frontier storage.
    expect_refusal(exact,earlier_frontier);
    check(heap.reinstall_serial_verified_cut(heap.last_handle(),exact) && unchanged(),
          "complete physical mark cut did not install");
    std::vector<std::uint64_t> dropped;
    heap.sweep([&](auto h,auto){dropped.push_back(h);});
    check(dropped==std::vector<std::uint64_t>{dead,successor} && heap.find(root) && heap.find(leaf) &&
          !heap.marked(heap.find(root)) && !heap.marked(heap.find(leaf)),
          "canonical sweep consumed the wrong complete installed mask");

    Heap aliased;
    const auto backing=aliased.create_object(0,0);
    const auto alias=aliased.retain_storage(backing,aliased.find(backing));
    check(alias!=backing,"test failed to create physical alias");
    aliased.mark(alias,aliased.find(alias));
    check(!aliased.reinstall_serial_verified_cut(aliased.last_handle(),std::array<Id,1>{static_cast<Id>(alias)}) &&
          aliased.marked(alias,aliased.find(alias)) && !aliased.marked(backing,aliased.find(backing)),
          "copy installer changed a distinct alias mark");
}

void exact_physical_rooted_closure() {
    using Heap=neura::nvm::Heap;
    Heap heap;
    const auto object=[&]{return static_cast<Id>(heap.create_object(0,1));};
    const auto root=object(),first=object(),back=object(),unrooted=object(),cycle=object(),stale=object();
    const auto link=[&](Id from,Id to){heap.set_field(heap.find(from),0,to);};
    link(root,first);
    link(first,back);
    link(back,first);
    link(unrooted,cycle);
    link(cycle,unrooted);
    heap.free(stale);
    const auto typed=[&](Heap::Ref row,const auto& offer) {
        heap.visit_fields_reverse(row,std::array<std::size_t,1>{0},offer);
    };
    const auto roots=std::array<Id,3>{0,stale,root};
    const auto missing_marks=[&] {
        for (auto id=heap.next_live(0);id;id=heap.next_live(id))
            if (heap.marked(heap.find(id))) return false;
        return true;
    };
    const auto rejects=[&](auto candidate,auto claimed_roots) {
        check(!heap.install_rooted_closure_cut(heap.last_handle(),candidate,claimed_roots,typed) &&
              missing_marks(),"failed exact live closure partially installed marks");
    };
    rejects(std::array<Id,2>{root,first},roots);
    rejects(std::array<Id,3>{first,root,back},roots);
    rejects(std::array<Id,4>{root,first,back,back},roots);
    rejects(std::array<Id,5>{root,first,back,unrooted,cycle},roots); // Closed but not rooted.
    rejects(std::array<Id,4>{root,first,back,stale},roots);
    rejects(std::array<Id,3>{root,first,back},std::array<Id,2>{root,unrooted});
    rejects(std::array<Id,3>{root,first,back},std::array<Id,2>{root,stale+1});
    check(!heap.install_rooted_closure_cut(heap.last_handle()-1,std::array<Id,3>{root,first,back},roots,typed) &&
          missing_marks(),"stale physical frontier installed before checking all nodes");
    check(heap.install_rooted_closure_cut(heap.last_handle(),std::array<Id,3>{root,first,back},roots,typed) &&
          heap.marked(heap.find(root)) && heap.marked(heap.find(first)) && heap.marked(heap.find(back)),
          "exact rooted cycle was not installed from empty canonical bits");
    check(!heap.install_rooted_closure_cut(heap.last_handle(),std::array<Id,3>{root,first,back},roots,typed) &&
          heap.marked(heap.find(root)) && heap.marked(heap.find(first)) && heap.marked(heap.find(back)) &&
          !heap.marked(heap.find(unrooted)),"dirty canonical bits changed on refusal");
    std::vector<std::uint64_t> reclaimed;
    heap.sweep([&](auto handle,auto){reclaimed.push_back(handle);});
    check(reclaimed==std::vector<std::uint64_t>{unrooted,cycle} && heap.find(root) &&
          heap.find(first) && heap.find(back) && !heap.marked(heap.find(back)),
          "sole serial sweep kept disconnected cycle or freed true closure");
}

void detach_pending_copied_cut() {
    Index graph(8);
    check(graph.publish({})==1 && graph.publish(std::array<Id,1>{1})==2,"detach setup");
    const auto old=graph.begin(std::array<Id,1>{2});
    std::latch pending(1),continue_after_revoke(1);
    Mark first=Mark::Cancelled,last=Mark::Pending;
    std::jthread worker([&] {
        first=old->step(1);
        pending.count_down();
        continue_after_revoke.wait();
        last=old->step(1);
    });
    pending.wait();
    const bool revoked=graph.detach(old);
    const bool absent=!graph.finish_current(old,std::array<Id,1>{2}) && !graph.finish(old);
    const bool mutating=graph.retire(1);
    auto fresh=graph.begin(std::array<Id,1>{2});
    continue_after_revoke.count_down();
    worker.join();
    check(first==Mark::Pending && last==Mark::Cancelled && revoked && absent && mutating && fresh,
          "revoking in-flight copied work waited for the helper or left the old cut consumable");
    finish_on_worker(fresh,1);
    auto current=graph.finish(fresh);
    check(current.has_value(),"new owner cut blocked by revoked copied Store");
    expect(*current,{2});
}

// Exercise this prerequisite with real Neura Object storage. The fixture
// explicitly mediates all mutations; this is not a production Heap barrier.
// In particular, the helper must finish after actual Heap storage disappears.
void actual_heap_handoff() {
    neura::nvm::Heap heap;
    Index cards(8);
    const auto create = [&] {
        const auto handle = heap.create_object(0, 2);
        const auto card = cards.publish({});
        check(card && *card == handle, "fixture ran out of exact heap/card registrations");
        return *card;
    };
    const auto first = create(), mid = create(), old = create(), leaf = create(), coincidental_scalar = create();
    const auto store_reference = [&](Id owner, Id replacement) {
        const auto entry = heap.find(owner);
        if (!entry || !cards.replace(owner, std::array<Id, 1>{replacement})) return false;
        heap.set_field(entry, 0, replacement);
        return true;
    };
    check(store_reference(first, mid) && store_reference(mid, old) && store_reference(old, leaf),
          "actual Heap graph could not be initialized");
    heap.set_field(heap.find(first), 1, coincidental_scalar); // This slot is scalar.
    std::vector<Id> initial{first};
    const std::array<std::size_t, 1> typed_fields{0};
    for (std::size_t i = 0; i < initial.size(); ++i) {
        heap.visit_fields_reverse(heap.find(initial[i]), typed_fields, [&](std::uint64_t value) {
            const auto id = static_cast<Id>(value);
            if (id && std::ranges::find(initial, id) == initial.end()) initial.push_back(id);
        });
    }
    check(initial.size() == 4, "fixture's real typed heap walk was wrong");

    auto job = cards.begin(std::array{first});
    std::latch started(1), changed(1);
    Mark initial_step = Mark::Cancelled, end = Mark::Cancelled;
    std::jthread helper([&] {
        initial_step = job->step(1);
        started.count_down();
        changed.wait();
        while ((end = job->step(1)) == Mark::Pending) {}
    });
    started.wait();
    // Publication and retirement go through the tested barrier first.
    // No helper has a Heap pointer. Neither of these recycled payloads
    // may get read by the marker after the storage was destroyed.
    const bool rewired = store_reference(mid, 0);
    const bool retired = cards.retire(old);
    if (retired) heap.free(old);
    heap.set_field(heap.find(first), 1, leaf);
    changed.count_down();
    helper.join();
    auto result = cards.finish(job);
    check(rewired && retired && !heap.find(old) && initial_step == Mark::Pending && end == Mark::Complete &&
          result && result->retained_before_images == 2, "actual Heap mutation did not overlap a valid mark epoch");
    expect(*result, std::move(initial));
}

// A real owner scalar field overwrite while the copied helper still has
// an unread typed node. The scalar bits name a real unreachable handle;
// neither this overwrite nor its shared initialization word creates an edge.
void pending_worker_scalar_heap_word() {
    using neura::nvm::Heap;
    Heap heap;
    Index cards(4);
    const auto root=heap.create_object(0,2);
    const auto live=heap.create_object(1,0);
    const auto dead=heap.create_object(1,0);
    check(cards.publish({})==root && cards.publish({})==live && cards.publish({})==dead,
          "exact heap/card owners separated");
    heap.set_field(heap.find(root),0,live);
    heap.set_field(heap.find(root),1,INT64_C(-7));
    check(cards.replace(static_cast<Id>(root),std::array<Id,1>{static_cast<Id>(live)}),
          "root card not seeded");
    const std::array<Id,1> roots{static_cast<Id>(root)};
    auto ticket=cards.begin(roots);
    check(static_cast<bool>(ticket),"pending scalar-cut ticket creation failed");
    std::latch pending(1), resume(1);
    Mark first=Mark::Cancelled;
    std::jthread worker([&] {
        first=ticket->step(1);
        pending.count_down();
        resume.wait();
        finish_on_worker(ticket,1);
    });
    pending.wait();
    const auto item=heap.find(root);
    // The owner changes only an already initialized signed i64 field.
    heap.set_field(item,1,dead);
    resume.count_down();
    worker.join();
    auto closed=cards.finish_current(ticket,roots);
    check(first==Mark::Pending && closed && heap.initialized(item,1) && heap.field(item,1)==dead,
          "scalar owner mutation lost unchanged pending copied custody");
    check(heap.install_rooted_closure_cut(closed->frontier(),closed->exact().reachable,roots,
        [&](Heap::Ref ref,const auto& visit) {
            if (heap.type(ref)==0) heap.visit_fields_reverse(ref,std::array<std::size_t,1>{0},visit);
        }),"actual live typed frontier changed after a scalar store");
    std::vector<std::uint64_t> removed;
    heap.sweep([&](auto h,auto){removed.push_back(h);});
    check(removed==std::vector<std::uint64_t>{dead} && heap.find(root) && heap.find(live) && !heap.find(dead) &&
          heap.field(heap.find(root),1)==dead,"scalar look-alike kept a handle alive or lost the stored bits");
}

// The helper pauses away from row locks with a copied frontier pending.
// Each variant performs one real ordinary reference store on the owner.
void one_changed_row_requires_fresh_physical_proof() {
    using neura::nvm::Heap;
    for (int variant=0;variant<3;++variant) {
        Heap heap;
        Index cards(4);
        const auto make=[&](Id layout,std::size_t fields) {
            const auto physical=heap.create_object(layout,fields);
            const auto logical=cards.publish({});
            check(logical && *logical==physical,"physical/copied IDs lost equality");
            return *logical;
        };
        const Id root=make(0,2), old=make(1,1), cycle=make(1,1), next=make(2,0);
        const Id preserve=variant==0 ? old : 0;
        heap.set_field(heap.find(root),0,old);
        heap.set_field(heap.find(root),1,preserve);
        heap.set_field(heap.find(old),0,cycle);
        heap.set_field(heap.find(cycle),0,old);
        const auto shape=std::array{old,preserve};
        check(cards.replace(root,std::span(shape).first(preserve ? 2 : 1)) &&
              cards.replace(old,std::array{cycle}) && cards.replace(cycle,std::array{old}),"root graph seed failed");
        const std::array initial_roots{root,next};
        // Variant 2 deliberately adds a formerly unreachable target.
        const auto roots=std::span(initial_roots).first(variant==2 ? 1 : 2);
        auto job=cards.begin(roots);
        check(static_cast<bool>(job),"could not arm rewrite test");
        std::latch pending(1),resume(1);
        Mark first=Mark::Cancelled;
        std::jthread worker([&] {
            first=job->step(1);
            pending.count_down();
            resume.wait();
            finish_on_worker(job,1);
        });
        pending.wait();
        heap.set_field(heap.find(root),0,next);
        const auto revised=std::array{next,preserve};
        const auto row=std::span(revised).first(preserve ? 2 : 1);
        const bool edited=cards.replace_for_exact_recheck(job,root,row);
        const bool duplicate=cards.replace_for_exact_recheck(job,root,row);
        resume.count_down();
        worker.join();
        check(first==Mark::Pending && edited && !duplicate && !cards.finish_current(job,roots) &&
              !cards.finish_after_exact_rewrite(job,std::array<Id,1>{old}),
              "dirty receipt bypassed ordinary current/one-write/typed-root fences");
        auto result=cards.finish_after_exact_rewrite(job,roots);
        check(result && result->historical.retained_before_images==1 &&
              !cards.finish_after_exact_rewrite(job,roots),"historical candidate custody was not one-shot");
        const auto visit=[&](Heap::Ref ref,const auto& offer) {
            const std::array<std::size_t,2> fields{0,1};
            heap.visit_fields_reverse(ref,std::span(fields).first(heap.field_count(ref)),offer);
        };
        const bool adopted=heap.install_rooted_closure_cut(result->frontier,result->historical.reachable,roots,visit);
        check(adopted==(variant==0),"live closure accepted a missing/unrooted member or rejected a preserved set");
        if (!adopted) {
            for (auto h=heap.next_live(0);h;h=heap.next_live(h))
                check(!heap.marked(heap.find(h)),"rejected plan changed a mark before serial fallback");
            std::vector<std::uint64_t> todo(roots.begin(),roots.end());
            for (std::size_t i=0;i<todo.size();++i) {
                const auto ref=heap.find(todo[i]);
                if (ref && heap.mark(ref)) visit(ref,[&](auto h){todo.push_back(h);});
            }
        }
        std::vector<std::uint64_t> released;
        heap.sweep([&](auto id,auto){released.push_back(id);});
        check((variant==0 ? released.empty() : released==std::vector<std::uint64_t>{old,cycle}) &&
              heap.find(root) && heap.find(next) && heap.field(heap.find(root),0)==next,
              "ordinary sweep disagreed with the final changed graph");
    }
}

// Force real copied progress to be pending while the owner rewrites two
// independent real object rows, then prove the final canonical graph.
void distinct_rewrite_pair_requires_exact_receipts() {
    using neura::nvm::Heap;
    for (int variant=0;variant<4;++variant) {
        Heap heap;
        Index cards(8);
        const auto make=[&](std::size_t fields) {
            const auto h=heap.create_object(0,fields);
            const auto id=cards.publish({});
            check(id && *id==h,"copied/real pair allocation differs");
            return *id;
        };
        const auto a=make(2),b=make(2),c=make(1),old_a=make(0),old_b=make(0),next_a=make(0),next_b=make(0);
        const Id preserve=variant==1 ? 0 : old_a;
        heap.set_field(heap.find(a),0,old_a); heap.set_field(heap.find(a),1,preserve);
        heap.set_field(heap.find(b),0,old_b); heap.set_field(heap.find(b),1,old_b);
        const std::array before_a{old_a,preserve};
        check(cards.replace(a,std::span(before_a).first(preserve ? 2 : 1)) &&
              cards.replace(b,std::array{old_b,old_b}),"initial copied pair row rejected");
        const std::array packet{a,b,c,next_a,next_b};
        const auto roots=std::span(packet).first(variant==2 ? 4 : packet.size());
        auto job=cards.begin(roots,Index::ExactRewriteWidth::DistinctPair);
        check(static_cast<bool>(job),"pair ticket unavailable");
        std::latch pending(1),resume(1);
        Mark first=Mark::Cancelled;
        std::jthread worker([&] {
            first=job->step(1);
            pending.count_down();
            resume.wait();
            finish_on_worker(job,1);
        });
        pending.wait();
        heap.set_field(heap.find(a),0,next_a);
        const std::array after_a{next_a,preserve};
        const auto ra=std::span(after_a).first(preserve ? 2 : 1);
        const bool edited_a=cards.replace_for_exact_recheck(job,a,ra);
        const bool partial=cards.finish_after_exact_rewrite(job,roots).has_value();
        const bool duplicate=cards.replace_for_exact_recheck(job,a,std::array{next_b});
        heap.set_field(heap.find(b),0,next_b);
        const bool edited_b=cards.replace_for_exact_recheck(job,b,std::array{next_b,old_b});
        const bool extra=cards.replace_for_exact_recheck(job,c,std::array{next_a});
        bool ordinary_extra=true;
        if (variant==3) {
            // An ordinary third write cannot be ignored or retroactively
            // included in the authenticated rewrite revision.
            heap.set_field(heap.find(c),0,next_a);
            ordinary_extra=cards.replace(c,std::array{next_a});
        }
        resume.count_down();
        worker.join();
        check(first==Mark::Pending && edited_a && edited_b && !partial && !duplicate && !extra &&
              ordinary_extra && !cards.finish_current(job,roots),"pair transaction lost exact copied ownership");
        auto result=cards.finish_after_exact_rewrite(job,roots);
        check((variant==3 ? !result : result && result->historical.retained_before_images==2),
              "wrong pair revision or missing first records");
        const auto visit=[&](Heap::Ref item,const auto& offer) {
            const std::array<std::size_t,2> typed{0,1};
            heap.visit_fields_reverse(item,std::span(typed).first(heap.field_count(item)),offer);
        };
        const bool adopted=result && heap.install_rooted_closure_cut(result->frontier,result->historical.reachable,roots,visit);
        check(adopted==(variant==0),"physical graph accepted an added, unrooted or unqualified third update");
        if (!adopted) {
            for (auto h=heap.next_live(0);h;h=heap.next_live(h))
                check(!heap.marked(heap.find(h)),"pair rejection changed the physical mark plane");
            std::vector<std::uint64_t> todo(roots.begin(),roots.end());
            for (std::size_t i=0;i<todo.size();++i) {
                auto ref=heap.find(todo[i]);
                if (ref && heap.mark(ref)) visit(ref,[&](auto h){todo.push_back(h);});
            }
        }
        std::vector<std::uint64_t> dropped;
        heap.sweep([&](auto h,auto){dropped.push_back(h);});
        check(dropped==(variant==1 ? std::vector<std::uint64_t>{old_a} : std::vector<std::uint64_t>{}) &&
              heap.field(heap.find(a),0)==next_a && heap.field(heap.find(b),0)==next_b,
              "owner sweep or reference outputs disagree with the actual final pair graph");
    }
}

// The worker has read only the head, not the row the owner changes
// twice. Neither the intermediate nor the final edge belongs to its cut.
void repeated_row_keeps_original_before_image() {
    using neura::nvm::Heap;
    Heap heap;
    Index cards(6);
    const auto make=[&](std::size_t fields) {
        const auto h=heap.create_object(static_cast<Id>(fields),fields);
        const auto id=cards.publish({});
        check(id && *id==h,"copied/physical same-row ID differs");
        return *id;
    };
    const auto head=make(1),owner=make(1),old=make(0),middle=make(0),last=make(0);
    heap.set_field(heap.find(head),0,owner);
    heap.set_field(heap.find(owner),0,old);
    check(cards.replace(head,std::array{owner}) && cards.replace(owner,std::array{old}),
          "same-row seed failed");
    const std::array roots{head};
    auto job=cards.begin(roots,Index::ExactRewriteWidth::SameRowPair);
    check(static_cast<bool>(job),"same-row ticket unavailable");
    std::latch pending(1),resume(1);
    Mark first=Mark::Cancelled;
    std::jthread worker([&] {
        first=job->step(1);
        pending.count_down();
        resume.wait();
        finish_on_worker(job,1);
    });
    pending.wait();
    heap.set_field(heap.find(owner),0,middle);
    const bool edited=cards.replace_for_exact_recheck(job,owner,std::array{middle});
    const bool incomplete=cards.finish_after_exact_rewrite(job,roots).has_value();
    const bool restored=cards.replace_for_exact_recheck(job,owner,std::array{old});
    const bool malformed=cards.replace_for_exact_recheck(job,owner,std::array{last+42});
    const bool foreign=cards.replace_for_exact_recheck(job,head,std::array{middle});
    heap.set_field(heap.find(owner),0,last);
    const bool second=cards.replace_for_exact_recheck(job,owner,std::array{last});
    const bool third=cards.replace_for_exact_recheck(job,owner,std::array{middle});
    const bool still_pending=cards.finish_after_exact_rewrite(job,roots).has_value();
    resume.count_down();
    worker.join();
    check(first==Mark::Pending && edited && second && !incomplete && !restored && !malformed &&
          !foreign && !third && !still_pending && !cards.finish_current(job,roots),
          "same-row tentative/malformed/extra write escaped the strict receipt");
    auto exact=cards.finish_after_exact_rewrite(job,roots);
    check(exact && exact->historical.retained_before_images==1 &&
          exact->historical.reachable==std::vector<Id>{head,owner,old} &&
          !cards.finish_after_exact_rewrite(job,roots),
          "worker observed an overwritten original card or a receipt was reused");
    const auto visit=[&](Heap::Ref ref,const auto& offer) {
        const std::array<std::size_t,1> typed{0};
        heap.visit_fields_reverse(ref,std::span(typed).first(heap.field_count(ref)),offer);
    };
    check(!heap.install_rooted_closure_cut(exact->frontier,exact->historical.reachable,roots,visit),
          "an initial edge image authorized an incompatible final graph");
    for (auto h=heap.next_live(0);h;h=heap.next_live(h))
        check(!heap.marked(heap.find(h)),"refused same-row plan partially marked the heap");
    std::vector<std::uint64_t> todo{head},removed;
    for (std::size_t i=0;i<todo.size();++i) {
        const auto ref=heap.find(todo[i]);
        if (ref && heap.mark(ref)) visit(ref,[&](auto h){todo.push_back(h);});
    }
    heap.sweep([&](auto h,auto){removed.push_back(h);});
    check(removed==std::vector<std::uint64_t>{old,middle} && heap.find(last) &&
          heap.field(heap.find(owner),0)==last,"serial fallback lost the final owner edge");
}

void rolling_final_preserves_the_pending_serial_cut() {
    using neura::nvm::Heap;
    using Audit=neura::nvm::detail::RollingFinalMark;
    Heap heap;
    auto audit=std::make_unique<Audit>();
    const auto row=[&](Heap::Ref ref) {
        Audit::Row out{true,static_cast<std::uint8_t>(heap.kind(ref)),0,heap.type(ref),heap.length(ref),{}};
        if (heap.field_count(ref)) {
            const auto target=heap.field(ref,0);
            if (target) out.edges[out.used++]=static_cast<Id>(target);
        }
        return out;
    };
    const auto make=[&](std::size_t fields) {
        auto h=heap.create_object(static_cast<Id>(fields),fields);
        audit->publish(h,row(heap.find(h)));
        return static_cast<Id>(h);
    };
    const auto rewrite=[&](Id h,Id target) {
        heap.set_field(heap.find(h),0,target);
        audit->rewrite(h,row(heap.find(h)));
    };
    const auto census=[&](const auto& receive) {
        for (auto h=heap.next_live(0);h;h=heap.next_live(h)) {
            const auto ref=heap.find(h);
            if (!receive(h,row(ref),heap.marked(h,ref))) return false;
        }
        return true;
    };
    const auto posted=[&](const auto& roots) {
        // Only an empty, sleeping executor may accept. Never advance its
        // work on the owner. Bounded retries belong exclusively to this test.
        const auto until=std::chrono::steady_clock::now()+std::chrono::seconds(2);
        do {
            if (audit->seal(true,heap.last_handle(),roots,census)) return true;
            std::this_thread::yield();
        } while (audit->active() && std::chrono::steady_clock::now()<until);
        return false;
    };
    const auto a=make(1),old=make(0),middle=make(0);
    rewrite(a,old);
    check(heap.mark(heap.find(a)) && heap.mark(heap.find(old)) && posted(std::array{a}),
          "opening serial mask not sealed");
    const auto drop=[&](auto id,auto){audit->retire(id);};
    heap.sweep(drop); // Retires the physical middle while the old packet remains immutable.
    const auto fresh=make(0),second_root=make(0),intermediate=make(0);
    rewrite(a,intermediate); rewrite(a,fresh);
    check(heap.mark(heap.find(a)) && heap.mark(heap.find(fresh)) && heap.mark(heap.find(second_root)) &&
          posted(std::array{a,second_root}),"another real cut could not roll after immutable pending work");
    heap.sweep(drop);
    check(!heap.find(middle) && !heap.find(old) && !heap.find(intermediate) && heap.find(fresh),"serial sweep ignored final survivor graph");
    audit->close();
    const auto done=audit->counts();
    check(done.posted==2 && done.checked==2 && !done.mismatch && !done.poisoned &&
          done.root_changes==1 && done.mask_changes==1 && done.first<done.last,"sealed-cut comparison is not exact");

    auto rejected=std::make_unique<Audit>();
    Audit::Row leaf{};
    leaf.live=true;
    rejected->publish(1,leaf);
    const auto impossible=[&](const auto&){return true;}; // Omits a known live physical row.
    check(!rejected->seal(false,1,std::array<Id,1>{1},impossible) && rejected->active(),
          "a pressure bypass consumed a census or poisoned the valid mirror");
    const auto until=std::chrono::steady_clock::now()+std::chrono::seconds(2);
    do {
        check(!rejected->seal(true,1,std::array<Id,1>{1},impossible),"omitted row was treated as empty leaf");
        std::this_thread::yield();
    } while (rejected->active() && std::chrono::steady_clock::now()<until);
    check(!rejected->active() && rejected->counts().poisoned==1 && !rejected->counts().posted,
          "missing physical row left the epoch usable");
    rejected->close();
}

void rolling_list_store_cannot_rewrite_a_claimed_packet() {
    using neura::nvm::Heap;
    using neura::nvm::EntryKind;
    using neura::nvm::ElementWidth;
    using Audit=neura::nvm::detail::RollingFinalMark;
    struct Gate {
        std::atomic<bool> entered{},released{};
    } gate;
    const auto latch=[](void* context) noexcept {
        auto& g=*static_cast<Gate*>(context);
        g.entered.store(true,std::memory_order_release);
        g.released.wait(false,std::memory_order_acquire);
    };
    auto audit=std::make_unique<Audit>(false,false,false,latch,&gate);
    struct Release {
        Gate& gate;
        ~Release() { gate.released.store(true,std::memory_order_release); gate.released.notify_all(); }
    } release{gate};
    Heap heap;
    const auto old=heap.create_object(0,0);
    const auto incoming=heap.create_object(0,0);
    // Force growth on the first append, without later overwriting the
    // pointer occupied by the old retained child.
    const auto h=heap.create_filled(EntryKind::List,1,ElementWidth::W8,8,old);
    const auto ref=heap.find(h);
    const auto row=[&](auto at) {
        const auto item=heap.find(at);
        Audit::Row out{true,static_cast<std::uint8_t>(heap.kind(item)),0,heap.type(item),heap.length(item),{}};
        if (at==h)
            heap.visit_elements_reverse(item,[&](auto edge) { out.edges[out.used++]=static_cast<Id>(edge); });
        return out;
    };
    audit->publish(old,row(old));
    audit->publish(incoming,row(incoming));
    audit->publish(h,row(h));
    const auto census=[&](const auto& receive) {
        for (auto at=heap.next_live(0);at;at=heap.next_live(at))
            if (!receive(at,row(at),heap.marked(at,heap.find(at)))) return false;
        return true;
    };
    const auto root=std::array{static_cast<Id>(h)};
    const auto seal=[&] {
        const auto until=std::chrono::steady_clock::now()+std::chrono::seconds(2);
        do {
            if (audit->seal(true,heap.last_handle(),root,census)) return true;
            std::this_thread::yield();
        } while (audit->active() && std::chrono::steady_clock::now()<until);
        return false;
    };
    check(heap.mark(ref) && heap.mark(heap.find(old)) && seal(),"old list row was not sealed");
    const auto until=std::chrono::steady_clock::now()+std::chrono::seconds(2);
    while (!gate.entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now()<until)
        std::this_thread::yield();
    check(gate.entered.load(std::memory_order_acquire),"worker did not claim old list packet");
    const auto address=reinterpret_cast<std::uintptr_t>(heap.elements(ref).data);
    heap.append(ref,incoming);
    check(ref==heap.find(h) && heap.length(ref)==9 && heap.version(ref)==1 &&
          reinterpret_cast<std::uintptr_t>(heap.elements(ref).data)!=address &&
          heap.element(ref,0)==old && heap.element(ref,8)==incoming,"controlled real list relocation not observed");
    audit->rewrite(h,row(h));
    const auto busy=audit->counts().busy;
    check(heap.mark(heap.find(incoming)) &&
          !audit->seal(true,heap.last_handle(),root,census) && audit->counts().busy==busy+1,
          "busy old packet was displaced by committed list rewrite");
    gate.released.store(true,std::memory_order_release);
    gate.released.notify_all();
    check(seal(),"post-append typed row was not sealed");
    audit->close();
    const auto stats=audit->counts();
    check(stats.checked==2 && stats.posted==2 && !stats.mismatch && !stats.poisoned,
          "immutable old and new physical list graphs were not independently qualified");
}

void bounded_premark_reuses_only_a_proven_final_set() {
    using Audit=neura::nvm::detail::RollingFinalMark;
    using Row=Audit::Row;
    const auto edge=[](std::initializer_list<Id> ids) {
        Row r{};
        r.live=true;
        std::ranges::copy(ids,r.edges.begin());
        r.used=static_cast<std::uint8_t>(ids.size());
        return r;
    };
    const std::array start{Row{},edge({2,3,4}),edge({4}),edge({4}),edge({}),edge({})};
    auto now=start;
    const auto witness=Audit::build_premark(start,5,std::array<Id,1>{1});
    check(witness.complete && witness.parents[4]==1 && !witness.members[5],"not an exact opening forest");
    const auto malformed=Audit::build_premark(start,5,std::array<Id,1>{9});
    check(!malformed.complete,"unknown opening root became a witness");
    Audit::Mask roots{};
    roots[1]=1;
    std::array<std::uint64_t,6> changed_revision{};
    std::size_t changed=0,avoided=0;
    const auto verify=[&] {
        return Audit::reconcile(witness,5,1,start,5,now,changed_revision,roots,changed,avoided);
    };
    now[2]=edge({3}); changed_revision[2]=2;
    check(verify() && changed==1 && avoided==3,"ordinary redundant edge write lost valid early reachability");
    roots[5]=1;
    check(!verify(),"new final root escaped the opening set");
    roots[5]=0; roots[1]=0;
    check(!verify(),"lost opening root was reused");
    roots[1]=1;
    now[2]=edge({5});
    check(!verify(),"new reachable object escaped the opening set");
    now[2]=edge({3}); now[1]=edge({2,3}); changed_revision[1]=3;
    check(!verify(),"lost chosen predecessor was repaired without proof");
    now[1]=start[1]; now[4]=Row{}; changed_revision[4]=4;
    check(!verify(),"retired member was resurrected");

    auto observer=std::make_unique<Audit>(false,true);
    observer->publish(1,edge({}));
    const std::array<Id,1> actual{1};
    const auto until=std::chrono::steady_clock::now()+std::chrono::seconds(2);
    bool armed=false;
    do { armed=observer->arm(actual); if (!armed) std::this_thread::yield(); }
    while (!armed && std::chrono::steady_clock::now()<until);
    check(armed,"real copied-slot witness did not arm");
    // Crossing the absolute target cut during pressure invalidates the
    // result even if it finished earlier or during explicit teardown.
    check(!observer->seal(false,1,actual,[](const auto&){throw std::logic_error("pressured census called"); return false;}),
          "pressure accepted a queued future witness");
    observer->close();
    check(observer->matched_premarks()==0 && observer->discarded_premarks()==1,
          "result for an expired cut was consumed during teardown");
}

void owner_preflight_shares_one_census_without_writing_marks() {
    using neura::nvm::Heap;
    using Audit=neura::nvm::detail::RollingFinalMark;
    for (const bool dirty:{false,true}) {
        Heap heap;
        auto audit=std::make_unique<Audit>(false,true,true);
        const auto old_child=heap.create_object(0,0); // Allocated before its parent.
        const auto head=heap.create_object(1,1);
        const auto extra=heap.create_object(0,0);
        heap.set_field(heap.find(head),0,old_child);
        Audit::Row leaf{}; leaf.live=true;
        Audit::Row object{true,0,1,1,1,{}};
        object.edges[0]=static_cast<Id>(old_child);
        const std::array rows{Audit::Row{},leaf,object,leaf};
        for (Id id=1;id<rows.size();++id) audit->publish(id,rows[id]);
        struct Roots {
            std::array<Id,1> first;
            std::span<const Id> ids() const { return first; }
        };
        const Roots roots{{static_cast<Id>(head)}};
        auto ranked=Audit::build_premark(rows,static_cast<Id>(extra),roots.ids());
        Audit::Mask root_mask{}; root_mask[head]=1;
        check(Audit::prove_ranked_cut(ranked,static_cast<Id>(extra),rows,root_mask) &&
              ranked.ranks[head]<ranked.ranks[old_child],"discovery rank incorrectly used handle order");
        auto broken=ranked;
        broken.ranks[old_child]=ranked.ranks[head];
        check(!Audit::prove_ranked_cut(broken,static_cast<Id>(extra),rows,root_mask),"duplicate discovery accepted");
        broken=ranked; broken.count=Audit::max_plan_members+1;
        check(!Audit::prove_ranked_cut(broken,static_cast<Id>(extra),rows,root_mask),"wide plan accepted");
        auto changed=rows;
        changed[head].edges[0]=static_cast<Id>(extra);
        check(!Audit::prove_ranked_cut(ranked,static_cast<Id>(extra),changed,root_mask),
              "new actual successor or disconnected old member accepted");

        bool armed=false,closed=false;
        const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(2);
        do {
            armed=audit->arm(roots.ids());
            if (!armed) std::this_thread::yield();
        } while (!armed && std::chrono::steady_clock::now()<end);
        check(armed,"exact rolling ticket never armed");
        std::size_t censuses=0;
        if (dirty) heap.mark(heap.find(extra));
        do {
            closed=audit->before_serial(heap.last_handle(),[&] { return std::optional{roots}; },
                [&](const auto& receive) {
                    ++censuses;
                    for (auto id=heap.next_live(0);id;id=heap.next_live(id)) {
                        const auto ref=heap.find(id);
                        if (!receive(id,rows[id],heap.marked(ref))) return false;
                    }
                    return true;
                });
            if (!closed) std::this_thread::yield();
        } while (!closed && std::chrono::steady_clock::now()<end);
        check(closed && censuses==1 && !heap.marked(heap.find(head)) && !heap.marked(heap.find(old_child)) &&
              heap.marked(heap.find(extra))==dirty,"read-only preflight rewrote mark plane or repeated census");
        heap.mark(heap.find(head));
        heap.mark(heap.find(old_child)); // Independent canonical serial result for this graph.
        const auto marks=[&](auto& mask) {
            for (auto id=heap.next_live(0);id;id=heap.next_live(id))
                if (heap.marked(heap.find(id))) mask[id]=1;
            return true;
        };
        check(audit->compare_serial(heap.last_handle(),marks)==!dirty &&
              !audit->compare_serial(heap.last_handle(),marks) && audit->agreed_preflights()==!dirty &&
              !audit->before_serial(heap.last_handle(),[&] { return std::optional{roots}; },
                                    [](const auto&){return true;}),
              "preflight consumed a dirty plane or reused the same serial receipt");
        audit->close();
    }
}

// Exercise the existing physical handoff with the checked rooted mask,
// before any canonical serial mark. This is a Heap composition test,
// not permission to combine the two application execution modes.
void rooted_mask_to_detached_sweep() {
    using neura::nvm::EntryKind;
    using neura::nvm::Heap;
    constexpr std::size_t large=768*1024;
    using Drop=std::pair<std::uint64_t,std::uint64_t>;
    const std::string payload(large,'x');
    const auto owner=std::this_thread::get_id();
    const auto run=[&](bool detached) {
        Heap heap;
        const auto root=heap.create_object(0,2);
        const auto kept=heap.create_text(EntryKind::Text,1,"kept");
        const auto dead_text=heap.create_text(EntryKind::Text,1,payload);
        const auto dead_bytes=heap.create_text(EntryKind::Bytes,2,payload);
        const auto overflow=heap.create_text(EntryKind::Text,1,payload);
        const auto small=heap.create_object(0,0);
        heap.set_field(heap.find(root),0,kept);
        heap.set_field(heap.find(root),1,dead_text); // A scalar happens to equal a dead handle.
        const std::array<Id,1> roots{static_cast<Id>(root)};
        const std::array<Id,2> discovery{static_cast<Id>(root),static_cast<Id>(kept)};
        const auto visit=[&](Heap::Ref item,auto&& edge) {
            if (heap.kind(item)==EntryKind::Object)
                heap.visit_fields_reverse(item,std::array<std::size_t,1>{0},edge);
        };
        if (detached) {
            check(!heap.install_rooted_closure_cut(small,roots,roots,visit) &&
                  !heap.marked(heap.find(root)) && !heap.marked(heap.find(kept)),
                  "incomplete rooted plan installed any ordinary marks");
            check(heap.install_rooted_closure_cut(small,discovery,roots,visit),
                  "exact rooted plan could not authorize ordinary owner sweep");
        } else {
            check(heap.mark(heap.find(root)) && heap.mark(heap.find(kept)), "serial test mark failed");
        }

        std::vector<Drop> drops;
        drops.reserve(4);
        const auto submitted=heap.sweep([&](auto id,auto cells) {
            check(std::this_thread::get_id()==owner,"detached helper ran an owner drop callback");
            drops.emplace_back(id,cells);
        },detached);
        check(drops==std::vector<Drop>{{dead_text,large+1},{dead_bytes,large+1},{overflow,large+1},{small,1}},
              "ordinary drop order or logical accounting changed");
        check(detached ? submitted>=2*large && submitted<3*large : submitted==0,
              "detached submission did not keep only the first two blocks within the byte cap");
        check(!heap.find(dead_text) && !heap.find(dead_bytes) && !heap.find(overflow) && !heap.find(small) &&
              heap.find(root) && heap.find(kept) && heap.text(heap.find(kept))=="kept" &&
              !heap.marked(heap.find(root)) && !heap.marked(heap.find(kept)) && heap.check().empty(),
              "owner did not retire handles and clear the mark plane before detached release");
        check(heap.create_object(0,0)==small+1, "detached work changed the handle frontier");
        check(heap.field(heap.find(root),0)==kept && heap.field(heap.find(root),1)==dead_text,
              "detached release affected live typed or scalar payload");
        return drops; // Destroy the Heap while the helper may still own the detached batch.
    };
    const auto serial=run(false);
    check(run(true)==serial,"rooted+detached stack disagreed with serial oracle");
}

// Independently compute reachability, then race real first/repeated writes
// against many bounded background reads, including overwritten unvisited rows.
void repeated_concurrent_differential() {
    constexpr Id count = 512;
    using Row = std::array<Id, 3>;
    std::mt19937 dice(0x5a7b);
    Index graph(count);
    std::vector<Row> original(count + 1);
    for (Id i = 1; i <= count; ++i) check(graph.publish({}) == i, "differential setup failed");
    for (Id i = 1; i < count; ++i) {
        original[i] = {i + 1, static_cast<Id>(dice() % (count + 1)), i};
        check(graph.replace(i, original[i]), "differential seed write failed");
    }
    for (int round = 0; round < 16; ++round) {
        std::vector<Id> exact, todo{1};
        std::vector<bool> covered(count + 1);
        while (!todo.empty()) {
            const auto id = todo.back();
            todo.pop_back();
            if (!id || covered[id]) continue;
            covered[id] = true;
            exact.push_back(id);
            for (const auto edge : original[id]) todo.push_back(edge);
        }
        const auto job = graph.begin(std::array<Id, 1>{1});
        std::latch start(2);
        std::jthread helper([&] { start.arrive_and_wait(); finish_on_worker(job, 3); });
        start.arrive_and_wait();
        for (Id i = 1; i <= count; ++i) {
            original[i] = {static_cast<Id>(dice() % (count + 1)), static_cast<Id>(dice() % (count + 1)), 0};
            check(graph.replace(i, original[i]) && graph.replace(i, original[i]), "concurrent owner write failed");
            if (i % 11 == 0) std::this_thread::yield();
        }
        helper.join();
        auto result = graph.finish(job);
        check(result && result->retained_before_images == count && result->rows_read == exact.size(), "wrong bounded differential accounting");
        expect(*result, std::move(exact));
    }
}

void refusal_and_lifetime() {
    Index::Ticket pinned;
    {
        Index graph(2);
        check(graph.publish({}) == 1 && graph.publish(std::array<Id, 1>{1}) == 2, "lifetime setup failed");
        check(!graph.begin(std::array<Id, Index::max_roots + 1>{}) && !graph.begin(std::array<Id, 1>{3}),
              "invalid roots admitted");
        const auto first = graph.begin(std::array<Id, 1>{2});
        check(first->step(1) == Mark::Pending && !graph.publish({}) && first->step(1) == Mark::Cancelled &&
              !graph.finish(first), "capacity failure published a partial mark");

        const auto second = graph.begin(std::array<Id, 1>{2});
        check(!graph.replace(2, std::array<Id, Index::max_edges + 1>{}) && !graph.finish(second) &&
              second->step(1) == Mark::Cancelled, "unsupported edge row did not invalidate epoch");
        const auto third = graph.begin(std::array<Id, 1>{2});
        check(!graph.cancel(first) && graph.cancel(third) && !graph.cancel(third) &&
              third->step(2) == Mark::Cancelled, "cancellation did not bind the exact generation");

        pinned = graph.begin(std::array<Id, 1>{2});
        bool denied = false;
        std::jthread foreign([&] {
            try { (void)graph.retire(1); }
            catch (const std::logic_error&) { denied = true; }
        });
        foreign.join();
        check(denied, "non-owner published a mutation");
    }
    check(pinned->step(1) == Mark::Cancelled, "owner shutdown left a usable old graph");

    Index larger(Index::max_cards);
    for (Id i = 1; i <= Index::max_cards; ++i)
        check(larger.publish({}) == i, "could not seed bounded graph");
    for (Id i = 1; i < Index::max_cards; ++i) check(larger.replace(i, std::array<Id, 1>{i + 1}), "chain write failed");
    auto job = larger.begin(std::array<Id, 1>{1});
    check(job->step(Index::max_cards) == Mark::Pending && !larger.finish(job), "requested budget bypassed hard batch cap");
    std::latch start(2);
    std::jthread other([&] { start.arrive_and_wait(); finish_on_worker(job, 1); });
    start.arrive_and_wait();
    const auto cancelled = larger.cancel(job);
    other.join();
    check(cancelled && !larger.finish(job) && job->step(1) == Mark::Cancelled, "racing revocation allowed a result");
}
} // namespace

int main() {
    try {
        mutation_during_mark();
        retire_an_already_saved_row();
        exact_current_cut();
        serial_verified_physical_installation();
        exact_physical_rooted_closure();
        detach_pending_copied_cut();
        actual_heap_handoff();
        pending_worker_scalar_heap_word();
        one_changed_row_requires_fresh_physical_proof();
        distinct_rewrite_pair_requires_exact_receipts();
        repeated_row_keeps_original_before_image();
        rolling_final_preserves_the_pending_serial_cut();
        rolling_list_store_cannot_rewrite_a_claimed_packet();
        bounded_premark_reuses_only_a_proven_final_set();
        owner_preflight_shares_one_census_without_writing_marks();
        rooted_mask_to_detached_sweep();
        repeated_concurrent_differential();
        refusal_and_lifetime();
        std::cout << "concurrent edge cards: timed witness, 16 differential epochs, bounded cancellation\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
