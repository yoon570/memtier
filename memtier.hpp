#pragma once
#include <limits>
#include <cstdint>
#include <unordered_map>
#include <vector>
#include <iostream>
#include <iomanip>
#include <cassert>
#include <algorithm>

namespace memtier {

// 4 KiB pages
static inline uint64_t page_num(uint64_t addr) { return addr >> 12; }

// Minimal counted-LRU primitives
class CountedLRU {
public:
    struct Node {
        uint64_t vp;        // page number
        uint64_t count;     // access_count (used by clist_; unclist may ignore)
        Node* prev;
        Node* next;
    };

    explicit CountedLRU(size_t cap=0) : cap_(cap), size_(0), head_(nullptr), tail_(nullptr) {}

    ~CountedLRU() { clear(); }

    void clear() {
        Node* cur = head_;
        while (cur) { Node* n = cur->next; delete cur; cur = n; }
        head_ = tail_ = nullptr;
        map_.clear();
        size_ = 0;
    }

    size_t size() const { return size_; }
    size_t cap()  const { return cap_;  }
    bool   full() const { return cap_ == 0 ? true : size_ >= cap_; }
    bool   empty() const { return size_ == 0; }

    bool contains(uint64_t vp) const { return map_.find(vp) != map_.end(); }

    // touch existing page -> move to MRU, ++count (if inc=true)
    // Return true if existed.
    bool touch(uint64_t vp, bool inc=true) {
        auto it = map_.find(vp);
        if (it == map_.end()) return false;
        Node* n = it->second;
        if (inc) ++n->count;
        if (n != head_) {
            unlink(n);
            push_front(n);
        }
        return true;
    }

    // Insert (or touch if exists). If insert over capacity, evicts LRU.
    // Returns evicted vp via out param; sets evicted=false if none.
    void insert_or_touch(uint64_t vp, bool inc_on_touch, bool& evicted, uint64_t& ev_vp) {
        evicted = false;
        ev_vp   = 0;
        auto it = map_.find(vp);
        if (it != map_.end()) {
            touch(vp, inc_on_touch);
            return;
        }
        if (cap_ == 0) return; // disabled list
        Node* n = new Node{vp, 1, nullptr, nullptr};
        push_front(n);
        map_[vp] = n;
        ++size_;
        if (size_ > cap_) {
            // evict tail
            Node* v = tail_;
            uint64_t vvp = v->vp;
            remove(vvp);
            evicted = true;
            ev_vp   = vvp;
        }
    }

    // Remove by vp (no-op if missing)
    void remove(uint64_t vp) {
        auto it = map_.find(vp);
        if (it == map_.end()) return;
        Node* n = it->second;
        unlink(n);
        map_.erase(it);
        delete n;
        --size_;
    }

    // Remove and return LRU vp; if empty returns false
    bool pop_lru(uint64_t& out_vp) {
        if (!tail_) return false;
        out_vp = tail_->vp;
        remove(out_vp);
        return true;
    }

    // Increment a node's count (if present)
    void increment(uint64_t vp, uint64_t delta=1) {
        auto it = map_.find(vp);
        if (it == map_.end()) return;
        it->second->count += delta;
    }

    // Return vp of node with maximum count; false if empty
    bool hottest(uint64_t& out_vp) const {
        if (!head_) return false;
        const Node* cur = head_;
        const Node* best = head_;
        while (cur) {
            if (cur->count > best->count) best = cur;
            cur = cur->next;
        }
        out_vp = best->vp;
        return true;
    }

    // NEW: get current count for a page (0 if absent)
    uint64_t get_count(uint64_t vp) const {
        auto it = map_.find(vp);
        return (it == map_.end()) ? 0ULL : it->second->count;
    }

private:
    void unlink(Node* n) {
        if (n->prev) n->prev->next = n->next; else head_ = n->next;
        if (n->next) n->next->prev = n->prev; else tail_ = n->prev;
        n->prev = n->next = nullptr;
    }
    void push_front(Node* n) {
        n->prev = nullptr;
        n->next = head_;
        if (head_) head_->prev = n;
        head_ = n;
        if (!tail_) tail_ = n;
    }

    size_t cap_;
    size_t size_;
    Node* head_;
    Node* tail_;
    std::unordered_map<uint64_t, Node*> map_;
};

// A plain LRU is the same structure but we ignore 'count' (still maintained).
using PlainLRU = CountedLRU;

// Shared accounting / base class
enum class PolicyKind { TMCC, DyLeCT, LRU, Banshee, BansheeM2 };

struct Counters {
    // interval
    uint64_t accesses=0, reads=0, writes=0;
    uint64_t unclist_hits=0, clist_hits=0;            // LRU only uses clist_hits
    uint64_t cpage_accesses=0;                   // compressed page fetch
    uint64_t unclist_prefills=0;                   // inserts into unclist when unclist had room
    uint64_t clist_inserts=0;                    // cpage->clist samples inserted
    uint64_t promotions=0;                    // clist->unclist promotions (LRU) or expands (single-tier)
    uint64_t demotions=0;                     // unclist evictions to cpage
    uint64_t read_expansions=0, write_expansions=0; // attribute promotion to current op
    // totals
    uint64_t accesses_T=0, reads_T=0, writes_T=0;
    uint64_t unclist_hits_T=0, clist_hits_T=0, cpage_accesses_T=0;
    uint64_t unclist_prefills_T=0, clist_inserts_T=0, promotions_T=0, demotions_T=0;
    uint64_t read_expansions_T=0, write_expansions_T=0;

    void add_interval_to_total() {
        accesses_T        += accesses;
        reads_T           += reads;
        writes_T          += writes;
        unclist_hits_T         += unclist_hits;
        clist_hits_T         += clist_hits;
        cpage_accesses_T     += cpage_accesses;
        unclist_prefills_T     += unclist_prefills;
        clist_inserts_T      += clist_inserts;
        promotions_T      += promotions;
        demotions_T       += demotions;
        read_expansions_T += read_expansions;
        write_expansions_T+= write_expansions;
    }
    void reset_interval() {
        accesses=reads=writes=unclist_hits=clist_hits=cpage_accesses=unclist_prefills=clist_inserts=promotions=demotions=0;
        read_expansions=write_expansions=0;
    }
};

struct BaseConfig {
    PolicyKind kind;
    // Capacities (in pages)
    size_t unclist_cap;            //  capacity (e.g., ~20% RSS)
    size_t clist_cap;            // clist_ capacity (~2K pages) ; ignored by TMCC/DyLeCT
    // Cadences (integers; 1 means "every time")
    uint32_t M1_unclist_refresh;   // unclist hit -> move-to-MRU every M1 hits
    uint32_t M2_promote;      // clist_->unclist every M2 ticks (see gating)
    uint32_t M3_hotlist;      // cpage access -> insert into clist every M3 (sampling)
    // Reporting
    uint64_t report_interval; // print interval
    std::ostream* out;        // sink
    // NEW knobs
    bool gate_on_compressed = false;   // Option-B: tick promotion only on cpage/clist activity
    uint32_t promote_min_count = 1;    // M4: require >= this count in clist to promote
};

struct BansheeConfig {
    size_t assoc = 0;
    size_t num_sets = 0;

    // Sampling
    double sampling_coeff = 1.0;
    double miss_ewma_alpha = 0.01;
    double miss_rate_est = 0.5;
    double miss_rate_min = 0.0;
    double miss_rate_max = 1.0;

    // Replacement control
    uint64_t threshold = 1;
    uint64_t max_count_value = 255;

    // Tag buffer
    size_t cand_per_set = 0;
};

// Parent class, contains all methods for shared accounting and reporting
class Policy {
public:
    explicit Policy(BaseConfig cfg)
    : cfg_(cfg),
      unclist_(cfg.unclist_cap),
      clist_(cfg.kind==PolicyKind::LRU ? cfg.clist_cap : 0),
      uc_epoch_(0),
      promote_epoch_(0),
      clist_sample_epoch_(0) {}

    virtual ~Policy() = default;

    // op: 'r' or 'w'; addr: virtual address
    virtual void update(char op, uint64_t addr) = 0;

    // Interval & final reports
    void ival_report() {
        if (!cfg_.out) return;
        if (ctr_.accesses < cfg_.report_interval) return;

        auto& os = *cfg_.out;
        os << "\n[Interval @ total " << (ctr_.accesses_T + ctr_.accesses) << " accesses]\n";
        print_common(os, /*totals=*/false);
        ctr_.add_interval_to_total();
        ctr_.reset_interval();
    }

    void final_report() {
        if (!cfg_.out) return;
        // dump remaining interval into totals
        ctr_.add_interval_to_total();
        auto& os = *cfg_.out;
        os << "\n[Final @ " << ctr_.accesses_T << " accesses]\n";
        print_common(os, /*totals=*/true);
    }

protected:
    void print_common(std::ostream& os, bool totals) const {
        // Pull counters (existing names → locals)
        const auto A  = totals ? ctr_.accesses_T        : ctr_.accesses;          // -> L2_misses_total
        const auto R  = totals ? ctr_.reads_T           : ctr_.reads;             // -> ReadMissCount
        const auto W  = totals ? ctr_.writes_T          : ctr_.writes;            // -> WriteBackCount (name kept to matclist_ target text)
        const auto UL = totals ? ctr_.unclist_hits_T         : ctr_.unclist_hits;           // -> Unclist Accesses
        const auto CL = totals ? ctr_.clist_hits_T         : ctr_.clist_hits;           // -> Cpage Accesses (if LRU)
        const auto CG = totals ? ctr_.cpage_accesses_T     : ctr_.cpage_accesses;       // -> Clist Accesses
        const auto UP = totals ? ctr_.unclist_prefills_T     : ctr_.unclist_prefills;       // -> Prefill
        const auto CI = totals ? ctr_.clist_inserts_T      : ctr_.clist_inserts;        // -> CPrefill (closest analogue)
        const auto PR = totals ? ctr_.promotions_T      : ctr_.promotions;        // -> PromotionCount
        // Demotions only needed for debug, removed from print as a result
        const auto RX = totals ? ctr_.read_expansions_T : ctr_.read_expansions;   // -> ReadExpansionCount
        const auto WX = totals ? ctr_.write_expansions_T: ctr_.write_expansions;  // -> WriteExpansionCount

        // Map to target-format names
        const double L2_misses_total        = static_cast<double>(A);
        const double cpage_access_total     = static_cast<double>(CG);
        const double unclist_access_total   = static_cast<double>(UL);
        const double clist_access_total      = static_cast<double>((cfg_.kind == PolicyKind::LRU) ? CL : 0); // 0 if not tracked
        const double read_expansion_count_total  = static_cast<double>(RX);
        const double write_expansion_count_total = static_cast<double>(WX);
        const double promotion_count_total       = static_cast<double>(PR);
        const double hotlist_count_total         = static_cast<double>(CI); // best available proxy
        const double unique_l2_miss_pages_count  = 0.0; // not tracked here
        const double read_miss_count_total       = static_cast<double>(R);
        const double write_miss_count_total      = static_cast<double>(W);
        const double unique_write_page_count     = 0.0; // not tracked here
        const double unique_read_page_count      = 0.0; // not tracked here
        const double read_compressed_access_total  = 0.0; // not tracked here
        const double write_compressed_access_total = 0.0; // not tracked here
        const double prefill   = static_cast<double>(UP);
        const double cprefill  = static_cast<double>(CI); // closest analogue

        auto pct = [](double part, double whole) -> double {
            return (whole > 0.0) ? (part / whole * 100.0) : 0.0;
        };

        os << "\n[Report @ " << static_cast<long long>(A) << " L2 misses]\n";

        os << "\nClist Accesses: " << static_cast<long long>(clist_access_total) << " ("
        << std::fixed << std::setprecision(2) << pct(clist_access_total, L2_misses_total) << "%)"
        << ", Unclist Accesses: " << static_cast<long long>(unclist_access_total) << " ("
        << std::fixed << std::setprecision(2) << pct(unclist_access_total, L2_misses_total) << "%)"
        << ", Cpage Accesses: "  << static_cast<long long>(cpage_access_total)  << " ("
        << std::fixed << std::setprecision(2) << pct(cpage_access_total,  L2_misses_total) << "%)"
        << ", Total: " << static_cast<long long>(clist_access_total + unclist_access_total + cpage_access_total);

        os << "\nReadExpansionCount: "  << static_cast<long long>(read_expansion_count_total) << "\n"
        << "WriteExpansionCount: "   << static_cast<long long>(write_expansion_count_total) << "\n"
        << "PromotionCount: "        << static_cast<long long>(promotion_count_total) << "\n"
        << "HotlistCount: "          << static_cast<long long>(hotlist_count_total) << "\n"
        << "UniquePages: "           << static_cast<long long>(unique_l2_miss_pages_count) << "\n"
        << "ReadMissCount: "         << static_cast<long long>(read_miss_count_total) << "\n"
        << "WriteBackCount: "        << static_cast<long long>(write_miss_count_total) << "\n"
        << "UniqueWritePageCount: "  << static_cast<long long>(unique_write_page_count) << "\n"
        << "UniqueReadPageCount: "   << static_cast<long long>(unique_read_page_count) << "\n"
        << "ReadCAccess: "           << static_cast<long long>(read_compressed_access_total) << "\n"
        << "WriteCAccess: "          << static_cast<long long>(write_compressed_access_total) << "\n"
        << "Expansion ratio: "
        << std::fixed << std::setprecision(6)
        << (
                (read_expansion_count_total + write_expansion_count_total) > 0.0
                ? ( (cpage_access_total + clist_access_total)
                    / (read_expansion_count_total + write_expansion_count_total) )
                : 0.0
            ) << "\n"
        << "Records: " << static_cast<long long>(read_miss_count_total + write_miss_count_total) << "\n"
        << "Prefill: " << static_cast<long long>(prefill) << "\n"
        << "CPrefill: " << static_cast<long long>(cprefill) << "\n";

        os << "================PROGRAM FINISHED================\n";
    }


    static inline bool is_read(char op) { return op != 'w'; }

    void bump_access(char op) {
        ++ctr_.accesses;
        if (is_read(op)) ++ctr_.reads; else ++ctr_.writes;
    }
    /* Record read/write expansion */
    void attribute_expansion(char op) {
        if (is_read(op)) { ++ctr_.read_expansions; }
        else             { ++ctr_.write_expansions; }
    }

    BaseConfig cfg_;
    PlainLRU   unclist_;     // unclist = uncompressed LRU
    CountedLRU clist_;     // clist_ = compressed hotlist (counted LRU). Unused for TMCC/DyLeCT.

    // global cadences
    uint64_t uc_epoch_;        // for M1
    uint64_t promote_epoch_;   // for M2
    uint64_t clist_sample_epoch_; // for M3

    Counters ctr_;
};


/* 
*  BansheePolicy is directly from the pseudocode... 
*  Current issue: expansion ratio is extremely high ~6k
*/
class BansheePolicy : public Policy {
public:
    struct MetaSet {
        std::unordered_map<uint64_t, uint64_t> count; // mapping tag -> count
        std::vector<uint64_t> cached;                 // DRAM cache contents (assoc ways)
        std::vector<uint64_t> candidates;             // Tag Buffer entries (tracked, not cached)
    };

    explicit BansheePolicy(BaseConfig base, BansheeConfig bc)
        : Policy(base), bc_(bc)
    {
        assert(bc_.assoc > 0);
        assert(cfg_.unclist_cap > 0);
        assert((cfg_.unclist_cap % bc_.assoc) == 0 && "unclist_cap divisible by assoc");
        bc_.num_sets = cfg_.unclist_cap / bc_.assoc;

        // If you don't already have this in BansheeConfig, add it:
        // bc_.cand_per_set = something >= assoc (e.g., 4*assoc).
        if (bc_.cand_per_set == 0) bc_.cand_per_set = bc_.assoc; // minimal fallback

        sets_.resize(bc_.num_sets);
        for (auto& s : sets_) {
            s.cached.reserve(bc_.assoc);
            s.candidates.reserve(bc_.cand_per_set);
        }
    }

    void update(char op, uint64_t addr) override {
        bump_access(op);

        const uint64_t tag = page_num(addr);
        const uint64_t set = tag % bc_.num_sets;
        MetaSet& meta = sets_[set];

        const bool hit_cached = contains(meta.cached, tag);
        if (hit_cached) ++ctr_.unclist_hits;    // keep your naming if you want
        else            ++ctr_.cpage_accesses;  // treat as miss

        // Miss-rate EWMA should reflect DRAM-cache miss rate (cached hit/miss).
        update_miss_rate_ewma(/*is_miss=*/!hit_cached);

        // ----------------------------
        // Algorithm 1 line 3: sampling
        // ----------------------------
        const double gate = clamp01(bc_.miss_rate_est * bc_.sampling_coeff);
        if (rand_unit() >= gate) {
            // Prose: if not sampled -> no metadata access, no replacement.
            return;
        }

        // "metadata = loadMetadata(tag)" is implicit here, from pseudocode

        // Algorithm 1 line 5: "if tag is in metadata"
        auto it = meta.count.find(tag);
        const bool tracked = (it != meta.count.end());

        if (tracked) {
            // lines 6-15
            uint64_t& cnt = it->second;
            cnt++;

            // lines 7-9: only if tag is in metadata.candidates (not cached)
            if (contains(meta.candidates, tag)) {
                const uint64_t min_cached = cached_min_count(meta);
                if (cnt > min_cached + bc_.threshold) {
                    // Insert requested page into DRAM cache, evict min-count cached page,
                    // and swap metadata of the two pages.
                    promote_from_candidates(meta, tag, op);
                }
            }

            // lines 10-15: saturation -> halve all counters
            if (cnt >= bc_.max_count_value) {
                for (auto& p : meta.count) p.second >>= 1;
                for (auto& p : meta.count) p.second = std::max<uint64_t>(p.second, 1); // Count should be 1 on insert
            }

            // line 16: storeMetadata(tag, meta) is implicit.
            return;
        }

        
        // Algorithm 1 lines 17-23: tag not in metadata
        // victim = random from metadata.candidates
        if (!meta.candidates.empty()) {
            const uint64_t victim = meta.candidates[std::rand() % meta.candidates.size()];
            const uint64_t victim_cnt = get_count_safe(meta, victim);

            // If victim.count is 0, 1/victim.count is invalid; real HW would not keep 0.
            // We treat 0 as 1 here to keep semantics meaningful.
            const uint64_t denom = std::max<uint64_t>(victim_cnt, 1ULL);
            if (rand_unit() < (1.0 / double(denom))) {
                // Replace victim (in the candidates list) with the requested page.
                replace_candidate(meta, victim, tag);

                // Ensure the new tag is now tracked in metadata
                meta.count.emplace(tag, 1ULL);
            }
        } else {
            // If no candidates exist yet, you need a policy choice.
            // Closest to intent: add the new tag as a candidate and start tracking.
            if (meta.candidates.size() < bc_.cand_per_set) {
                meta.candidates.push_back(tag);
                meta.count.emplace(tag, 1ULL);
            }
        }

        // line 24 end; storeMetadata implicit.
        (void)op;
    }

private:
    BansheeConfig bc_;
    std::vector<MetaSet> sets_;

    void update_miss_rate_ewma(bool is_miss) {
        const double sample = is_miss ? 1.0 : 0.0;
        const double a = bc_.miss_ewma_alpha;
        bc_.miss_rate_est = (1.0 - a) * bc_.miss_rate_est + a * sample;
        bc_.miss_rate_est = std::max(bc_.miss_rate_min, std::min(bc_.miss_rate_max, bc_.miss_rate_est));
    }

    static bool contains(const std::vector<uint64_t>& v, uint64_t x) {
        return std::find(v.begin(), v.end(), x) != v.end();
    }

    static double rand_unit() {
        return double(std::rand()) / double(RAND_MAX);
    }

    static double clamp01(double x) {
        if (x < 0.0) return 0.0;
        if (x > 1.0) return 1.0;
        return x;
    }

    static uint64_t get_count_safe(const MetaSet& m, uint64_t tag) {
        auto it = m.count.find(tag);
        return (it == m.count.end()) ? 0ULL : it->second;
    }

    uint64_t cached_min_count(const MetaSet& m) const {
        if (m.cached.empty()) return 0;
        uint64_t mn = std::numeric_limits<uint64_t>::max();
        for (uint64_t t : m.cached) mn = std::min(mn, get_count_safe(m, t));
        return (mn == std::numeric_limits<uint64_t>::max()) ? 0ULL : mn;
    }

    void promote_from_candidates(MetaSet& meta, uint64_t tag, char op) {
        // Ensure the tag is not already cached (it should be a candidate).
        // Pick cached victim with minimum count.
        if (meta.cached.size() < bc_.assoc) {
            // Empty way: just cache it, and remove from candidates.
            meta.cached.push_back(tag);
            erase_one(meta.candidates, tag);
            attribute_expansion(op);
            return;
        }

        uint64_t victim = meta.cached[0];
        uint64_t minc   = get_count_safe(meta, victim);
        for (uint64_t t : meta.cached) {
            const uint64_t c = get_count_safe(meta, t);
            if (c < minc) { victim = t; minc = c; }
        }

        // Replace victim in cached with tag.
        for (auto& t : meta.cached) {
            if (t == victim) { t = tag; break; }
        }

        // Remove tag from candidates; optionally move victim into candidates (swap metadata intent).
        erase_one(meta.candidates, tag);
        if (meta.candidates.size() < bc_.cand_per_set) {
            meta.candidates.push_back(victim);
        } else if (!meta.candidates.empty()) {
            // If candidates full, evict a random candidate entry to make room for victim.
            meta.candidates[std::rand() % meta.candidates.size()] = victim;
        }

        // "Swap the metadata of the two pages": necessary? Mimicking the Banshee pseudocode
        std::swap(meta.count[tag], meta.count[victim]);

        attribute_expansion(op);
    }

    static void erase_one(std::vector<uint64_t>& v, uint64_t x) { // Deletion
        auto it = std::find(v.begin(), v.end(), x);
        if (it != v.end()) v.erase(it);
    }

    static void replace_candidate(MetaSet& meta, uint64_t victim, uint64_t tag) { // Cache entry replacement
        auto it = std::find(meta.candidates.begin(), meta.candidates.end(), victim);
        if (it != meta.candidates.end()) *it = tag;
    }
};

// LRU policy: cpage (implicit) → clist → unclist
class LRUPolicy : public Policy {
public:
    explicit LRUPolicy(BaseConfig cfg) : Policy(cfg) {
        assert(cfg_.kind == PolicyKind::LRU);
    }

    void update(char op, uint64_t addr) override {
        const uint64_t vp = page_num(addr);
        bump_access(op);

        bool touched_compressed = false; // true if cpage or clist was touched

        // 1) unclist hit?
        if (unclist_.contains(vp)) {
            ++ctr_.unclist_hits;
            // unclist refresh throttled by M1
            if (++uc_epoch_ >= std::max<uint32_t>(1, cfg_.M1_unclist_refresh)) { // PROMOTION
                uc_epoch_ = 0;
                bool ev=false; uint64_t ev_vp=0;
                unclist_.insert_or_touch(vp, /*inc_on_touch*/false, ev, ev_vp); // MRU refresh
                ++ctr_.promotions;
            } else { // NO PROMOTION
                unclist_.increment(vp);
            }
            // NOTE: if gating is ON, we do NOT tick promotion cadence on unclist hits
            // Attempt expansion after unclist hit only if gating is OFF
            if (!cfg_.gate_on_compressed) maybe_expand(op, /*tick=*/true);
            return;
        }

        // 2) clist_ hit?
        if (clist_.contains(vp)) {
            ++ctr_.clist_hits;
            clist_.touch(vp, /*inc*/true); // clist_ reordering is NOT M3-gated (intentional)
            touched_compressed = true;
        } else { // MISS BOTH LISTS
            // 3) cpage access
            ++ctr_.cpage_accesses;

            if (!unclist_.full()) { // PREFILL, NOT GATED BY M2
                bool ev=false; uint64_t ev_vp=0;
                unclist_.insert_or_touch(vp, /*inc_on_touch*/false, ev, ev_vp); // insert MRU
                ++ctr_.unclist_prefills; // prefill does not touch clist_; do not set touched_compressed
            } else {
                // unclist full: stage via clist_ sampling every M3 cpage-accesses
                if (++clist_sample_epoch_ >= std::max<uint32_t>(1, cfg_.M3_hotlist)) {
                    clist_sample_epoch_ = 0;
                    bool ev=false; uint64_t ev_vp=0;
                    clist_.insert_or_touch(vp, /*inc_on_touch*/true, ev, ev_vp);
                    ++ctr_.clist_inserts;
                    touched_compressed = true;
                }
            }
        }

        // 4) Promotion cadence:
        //    - If gating ON, only tick when compressed tiers were touched
        //    - If gating OFF, tick on every access (uniform cadence)
        if (cfg_.gate_on_compressed) {
            if (touched_compressed) maybe_expand(op, /*tick=*/true);
        } else {
            maybe_expand(op, /*tick=*/true);
        }
    }

private:
    void maybe_expand(char op, bool tick) {
        if (tick) ++promote_epoch_;
        if (promote_epoch_ < std::max<uint32_t>(1, cfg_.M2_promote)) return;

        // Try to promote the hottest if it meets min-count threshold
        uint64_t hot_vp = 0;
        if (!clist_.hottest(hot_vp)) return;

        uint64_t c = clist_.get_count(hot_vp);
        if (c < std::max<uint32_t>(1, cfg_.promote_min_count)) {
            // Do NOT reset epoch; try again on next tick, count too low
            return;
        }

        // Remove hottest from clist_
        clist_.remove(hot_vp);

        // Insert into unclist MRU, evicting its LRU to cpage if needed
        bool ev=false; uint64_t ev_vp=0;
        unclist_.insert_or_touch(hot_vp, /*inc_on_touch*/false, ev, ev_vp);
        if (ev) { ++ctr_.demotions; } // unclist LRU demoted to cpage, debug statistics

        attribute_expansion(op);
        promote_epoch_ = 0; // reset only on successful promotion
    }
};

// Single-tier baselines: TMCC / DyLeCT
class SingleTierPolicy : public Policy {
public:
    explicit SingleTierPolicy(BaseConfig cfg) : Policy(cfg) {
        assert(cfg_.kind == PolicyKind::TMCC || cfg_.kind == PolicyKind::DyLeCT);
        // clist_ capacity is zero; unused
    }

    void update(char op, uint64_t addr) override {
        const uint64_t vp = page_num(addr);
        bump_access(op);

        // unclist hit?
        if (unclist_.contains(vp)) {
            ++ctr_.unclist_hits;
            if (++uc_epoch_ >= std::max<uint32_t>(1, cfg_.M1_unclist_refresh)) {
                uc_epoch_ = 0;
                bool ev=false; uint64_t ev_vp=0;
                unclist_.insert_or_touch(vp, /*inc_on_touch*/false, ev, ev_vp); // touch MRU
            } else {
                unclist_.increment(vp);
            }
            return;
        }

        // cpage access (not in unclist)
        ++ctr_.cpage_accesses;

        if (!unclist_.full()) {
            // prefill (expand) immediately if space
            bool ev=false; uint64_t ev_vp=0;
            unclist_.insert_or_touch(vp, /*inc_on_touch*/false, ev, ev_vp);
            ++ctr_.unclist_prefills;
            return;
        }

        // unclist full: Expand current page at cadence M2 (global)
        if (++promote_epoch_ >= std::max<uint32_t>(1, cfg_.M2_promote)) {
            promote_epoch_ = 0;
            bool ev=false; uint64_t ev_vp=0;
            unclist_.insert_or_touch(vp, /*inc_on_touch*/false, ev, ev_vp); // insert MRU
            if (ev) { ++ctr_.demotions; }         // LRU -> cpage
            attribute_expansion(op);
        }
    }
};

// Factory helpers
inline Policy* make_tmcc(size_t unclist_cap, uint32_t M1, uint32_t M2, uint64_t report_ivl, std::ostream& os) {
    BaseConfig cfg{PolicyKind::TMCC, unclist_cap, 0, M1, M2, 1, report_ivl, &os};
    return new SingleTierPolicy(cfg);
}
inline Policy* make_dylect(size_t unclist_cap, uint32_t M1, uint32_t M2, uint64_t report_ivl, std::ostream& os) {
    BaseConfig cfg{PolicyKind::DyLeCT, unclist_cap, 0, M1, M2, 1, report_ivl, &os};
    return new SingleTierPolicy(cfg);
}
// NEW: extended LRU factory with gating + min_count (defaults keep old behavior)
inline Policy* make_LRU(size_t unclist_cap, size_t clist_cap, uint32_t M1, uint32_t M2, uint32_t M3,
                         uint64_t report_ivl, std::ostream& os,
                         bool gate_on_compressed=false, uint32_t promote_min_count=1) {
    BaseConfig cfg{PolicyKind::LRU, unclist_cap, clist_cap, M1, M2, M3, report_ivl, &os,
                   gate_on_compressed, promote_min_count};
    return new LRUPolicy(cfg);
}

inline Policy* make_banshee(size_t unclist_cap,
                            uint32_t M2,
                            uint64_t report_ivl,
                            std::ostream& os,
                            size_t assoc,
                            double sampling_coeff,
                            double ewma_alpha,
                            uint64_t threshold)
{
    BaseConfig cfg{PolicyKind::Banshee, unclist_cap, 0,
                   /*M1*/ 1, /*M2*/ M2, /*M3*/ 1,
                   report_ivl, &os};

    BansheeConfig bc;
    bc.assoc          = assoc;
    bc.sampling_coeff = sampling_coeff;
    bc.miss_ewma_alpha= ewma_alpha;
    bc.threshold      = threshold;

    // num_sets computed inside ctor from unclist_cap/assoc
    return new memtier::BansheePolicy(cfg, bc);
}
    

} // namespace memtier

