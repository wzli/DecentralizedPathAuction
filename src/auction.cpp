#include <decentralized_path_auction/auction.hpp>

namespace decentralized_path_auction {

static void unlinkBids(Auction::Bids& bids) {
    for (auto& bid : bids) {
        if (bid.second.next) {
            bid.second.next->prev = bid.second.prev;
        }
        if (bid.second.prev) {
            bid.second.prev->next = bid.second.next;
        }
    }
}

Auction::Auction(float start_price)
        : _bids({{start_price, {""}}}) {}

Auction::~Auction() {
    unlinkBids(_bids);
}

void Auction::clearBids(float start_price) {
    Bids new_bids{{start_price, {""}}};
    unlinkBids(_bids);
    _bids.swap(new_bids);
}

Auction::Error Auction::insertBid(const std::string& bidder, float price, float duration, Bid*& prev) {
    // must contain bidder name
    if (bidder.empty()) {
        return BIDDER_EMPTY;
    }
    // must be greater than start price
    if (price <= _bids.begin()->first) {
        return PRICE_BELOW_START;
    }
    // positive duration only
    if (duration < 0) {
        return DURATION_NEGATIVE;
    }
    // linked bids must be from the same bidder
    if (prev && prev->bidder != bidder) {
        return BIDDER_MISMATCH;
    }
    // insert bid
    auto [it, result] = _bids.insert({price, {bidder, duration}});
    // reject if same price bid already exists
    if (!result) {
        return PRICE_ALREADY_EXIST;
    }
    // update prev and next link
    if (prev) {
        if ((it->second.next = prev->next)) {
            prev->next->prev = &it->second;
        }
        prev->next = &it->second;
    }
    it->second.prev = prev;
    prev = &it->second;
    // update higher and lower link
    if (std::next(it) != _bids.end()) {
        std::next(it)->second.lower = &it->second;
        it->second.higher = &std::next(it)->second;
    }
    // start bid must exist
    assert(std::prev(it) != _bids.end());
    std::prev(it)->second.higher = &it->second;
    it->second.lower = &std::prev(it)->second;
    return SUCCESS;
}

Auction::Error Auction::removeBid(const std::string& bidder, float price) {
    // don't remove start price
    if (bidder.empty()) {
        return BIDDER_EMPTY;
    }
    // only delete when price and bidder matches
    auto found = _bids.find(price);
    if (found == _bids.end()) {
        return PRICE_NOT_FOUND;
    }
    auto& bid = found->second;
    if (bid.bidder != bidder) {
        return BIDDER_NOT_FOUND;
    }
    // fix links after deletion
    if (bid.next) {
        bid.next->prev = bid.prev;
    }
    if (bid.prev) {
        bid.prev->next = bid.next;
    }
    if (std::next(found) != _bids.end()) {
        std::next(found)->second.lower = bid.lower;
    }
    assert(std::prev(found) != _bids.end());
    std::prev(found)->second.higher = bid.higher;
    // erase bid
    _bids.erase(found);
    return SUCCESS;
}

Auction::Error Auction::changeBid(float old_price, float new_price) {
    // find old bid
    auto found = _bids.find(old_price);
    if (found == _bids.end()) {
        return PRICE_NOT_FOUND;
    }
    // insert new bid
    auto bid = &found->second;
    if (auto error = insertBid(bid->bidder, new_price, bid->duration, bid)) {
        return error;
    }
    // remove old bid
    if (auto error = removeBid(bid->bidder, old_price)) {
        return error;
    }
    return SUCCESS;
}

Auction::Bids::const_iterator Auction::getHigherBid(float price, const std::string& exclude_bidder) const {
    auto bid = _bids.upper_bound(price);
    while (!exclude_bidder.empty() && bid != _bids.end() && bid->second.bidder == exclude_bidder) {
        ++bid;
    }
    return bid;
}

Auction::Bids::const_iterator Auction::getHighestBid(const std::string& exclude_bidder) const {
    auto bid = std::prev(_bids.end());
    while (!exclude_bidder.empty() && bid != _bids.begin() && bid->second.bidder == exclude_bidder) {
        --bid;
    }
    return bid;
}

bool Auction::Bid::detectCycle(std::vector<CycleVisit>& visits, size_t nonce, const std::string& exclude_bidder) const {
    assert(id < visits.size());
    // cycle occured if previously visited ancestor bid was visited again
    if (visits[id].nonce == nonce) {
        return visits[id].in_cycle;
    }
    // mark traversed bids as visited
    visits[id].nonce = nonce;
    visits[id].in_cycle = 1;
    bool next_temp = next && visits[next->id].in_cycle >> 1 && visits[next->id].nonce == nonce;
    // detect cycle for next bids in time (first by auction rank, then by path sequence)
    return (visits[id].in_cycle =
                    // detect cycle at next lower bid
            (lower && lower->detectCycle(visits, nonce, exclude_bidder)) ||
            // skip the current bid's path if the bidder is excluded
            (bidder != exclude_bidder &&
                    // detect cycle at next lower bid of previous bid
                    ((prev && prev->lower && prev->lower->detectCycle(visits, nonce, exclude_bidder)) ||
                            // clear flag on next bid for temporary bids inbetween existing bids
                            (next && (visits[next->id].nonce -= next_temp,
                                             // detect cycle at next bid
                                             next->detectCycle(visits, nonce, exclude_bidder),
                                             // restore temporary bid flag after call
                                             (visits[next->id].in_cycle |= next_temp << 1) & 1)))));
}

float Auction::Bid::waitDuration(const std::string& exclude_bidder) const {
    thread_local std::vector<bool> visits;
    if (id >= visits.size()) {
        visits.resize(id + 1);
    }
    if (visits[id]) {
        return std::numeric_limits<float>::max();
    }
    visits[id] = true;
    float higher_wait_duration = higher ? higher->waitDuration(exclude_bidder) : 0;
    float prev_wait_duration =
            bidder == exclude_bidder ? 0 : (duration + (prev ? prev->waitDuration(exclude_bidder) : 0));
    visits[id] = false;
    return std::max(higher_wait_duration, prev_wait_duration);
}

}  // namespace decentralized_path_auction
