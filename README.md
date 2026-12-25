# DecentralizedPathAuction

A C++17 library (`decentralized_path_auction`) for decentralized, auction-based multi-agent path planning on directed spatial graphs. Agents iteratively plan paths across node-level ordered auctions, chain bids to track wait dependencies and reject deadlocking cycles, and coordinate execution progress through a shared synchronization layer.

## Overview & Architecture

Each node in the spatial graph owns an `Auction` backed by an ordered `std::map<float, Auction::Bid>` initialized with a sentinel empty-bidder start price. An agent's `Path` is a sequence of `Visit` entries across nodes; when committed to the graph, each visit inserts a `Bid` linked along two orthogonal chains:

- **Price order within a node** (`lower` / `higher`) representing relative priority between agents contesting the same node.
- **Path sequence across nodes** (`prev` / `next`) belonging to a single agent's trajectory.

Together, these links form a dependency graph over bids that enables:

- **Deadlock / cycle rejection** via `Auction::Bid::detectCycle` during both path search and path commit.
- **Wait-time estimation** via `Auction::Bid::waitDuration`, propagating upstream and higher-priority durations across linked bids.
- **Conflict resolution by bidding** in `PathSearch`, which prices visits based on cost surplus relative to the second-best alternative, supports passive/fallback parking when destinations are empty or exceed `fallback_cost`, and caches per-bid cost estimates across iterations.
- **Execution synchronization** in `PathSync`, which atomically validates and commits path updates, rejects stale `path_id`s or cycle-inducing paths (reverting on `PATH_CAUSES_CYCLE`), tracks progress (`progress_min` / `progress_max`), removes completed bids, claims active nodes at `FLT_MAX`, and reports blocking status via `checkWaitStatus`.

```mermaid
flowchart LR
    subgraph GraphLayer["Spatial Graph Layer"]
        Graph["Graph (extends NodeRTree)"]
        RTree["Boost.Geometry R*-tree (max 16)"]
        Node["Node (position, state, edges)"]
        Graph -->|"owns and clears"| Node
        Graph -->|"indexes"| RTree
        RTree -->|"spatial queries"| Node
    end

    subgraph AuctionLayer["Per-Node Auction Layer"]
        Auction["Auction (price-ordered bid map)"]
        Bid["Bid (prev/next, lower/higher, DenseId)"]
        Node -->|"holds"| Auction
        Auction -->|"stores"| Bid
        Bid -->|"detectCycle and waitDuration"| Bid
    end

    subgraph AgentLoop["Agent Planning & Sync Loop"]
        Select["PathSearch::selectSource"]
        Search["PathSearch::iterate (cost cache)"]
        Sync["PathSync::updatePath"]
        Wait["PathSync::checkWaitStatus"]
        Progress["PathSync::updateProgress"]

        Select -->|"initial Visit"| Search
        Search -->|"Path"| Sync
        Sync -->|"commit or revert on cycle"| Auction
        Sync -->|"committed PathInfo"| Wait
        Wait -->|"SOURCE_NODE_OUTBID"| Select
        Wait -->|"unblocked range"| Progress
        Progress -->|"release past bids / claim FLT_MAX"| Auction
        Progress -->|"replan next round"| Search
    end

    RTree -->|"nearest destination lookup"| Search
    Bid -->|"bid prices, wait times, cycles"| Search
```

## Key Components & API

All public headers live under `include/decentralized_path_auction/` inside namespace `decentralized_path_auction`.

| Header | Type / Symbol | Role |
| --- | --- | --- |
| `graph.hpp` | `Point`, `DPA_NDIM` | Cartesian float point `bg::model::point<float, DPA_NDIM, bg::cs::cartesian>`. `DPA_NDIM` defaults to `3`. |
| `graph.hpp` | `Node`, `NodePtr`, `Nodes` | Graph vertex with `const Point position`, `Node::State`, `edges`, `Auction`, `void* custom_data`, and `Node::validate`. |
| `graph.hpp` | `Visit`, `Path` | A `Visit` stores `node`, `price`, `duration`, `base_price`, `cost_estimate`, and `time_estimate`; `Path` is `std::vector<Visit>`. |
| `graph.hpp` | `NodeRTree` | Spatial index wrapping `bg::index::rtree<std::pair<Point, NodePtr>, bg::index::rstar<16>>` with `insertNode`, `removeNode`, `clearNodes`, `query`, `findNode`, `findNearestNode`, `findAnyNode`, `getNodes`, and `containsNode`. |
| `graph.hpp` | `Graph` | Movable, non-copyable `NodeRTree` subclass that owns nodes and clears `edges` while setting `Node::DELETED` on removal/destruction to break `shared_ptr` cycles. |
| `auction.hpp` | `Auction` | Non-copyable, non-movable per-node bid map (`std::map<float, Bid>`) with `insertBid`, `removeBid`, `changeBid`, `clearBids`, `getBids`, `getHigherBid`, and `getHighestBid`. |
| `auction.hpp` | `Auction::Bid` | Linked bid record containing `bidder`, `duration`, `DenseId<Bid> id`, `prev`/`next`/`lower`/`higher` pointers, `detectCycle`, `waitDuration`, and `head`. |
| `auction.hpp` | `DenseId<T>`, `CycleVisit` | Lock-free recycled integer ID allocator (backed by `boost::lockfree::queue`) and packed traversal marker for cycle checks. |
| `path_search.hpp` | `PathSearch` | Iterative single-agent planner with `Config`, `TravelTime`, `setDestinations`, `getDestinations`, `selectSource`, `iterate(path, iterations = 0)`, `iterate(path, iterations, fallback_cost)`, `resetCostEstimates`, and `travelDistance`. |
| `path_sync.hpp` | `PathSync` | Movable, non-copyable coordinator storing `Paths` (`std::unordered_map<std::string, PathInfo>`) with `updatePath`, `updateProgress`, `removePath`, `clearPaths`, `checkWaitStatus`, `getPaths`, and `validate`. |

### `Node::State`

`Node::State` values are ordered and compared with ordinal operators (`<=`, `<`, `>=`) in `NodeRTree`, `PathSearch`, and `PathSync`:

| State | Meaning |
| --- | --- |
| `DEFAULT` | Normal traversable, parkable, and fallback-eligible node. |
| `NO_FALLBACK` | Valid explicit destination, excluded from passive/fallback parking queries. |
| `NO_PARKING` | Traversable, rejected as a destination node. |
| `NO_STOPPING` | Cannot wait at this node when a higher-priority bid requires delaying arrival; also not parkable. |
| `DISABLED` | Ignored during search and rejected as a source or visit. |
| `DELETED` | Invalid node state assigned when removed from or cleared by `Graph`. |

### `PathSearch::Config`

| Field | Type | Default | Constraint (`validate()`) |
| --- | --- | --- | --- |
| `agent_id` | `std::string` | `""` | Must be non-empty. |
| `cost_limit` | `float` | `FLT_MAX` | Must be `> 0`. |
| `price_increment` | `float` | `1` | Must be `> 0`. |
| `time_exchange_rate` | `float` | `1` | Must be `> 0`. |
| `travel_time` | `TravelTime` | `PathSearch::travelDistance` | Must be non-null; returned travel time must be positive (`assert(travel_time > 0)`). |

`TravelTime` has signature `std::function<float(const NodePtr& prev, const NodePtr& cur, const NodePtr& next)>`.

When `setDestinations({})` is called with an empty vector, `PathSearch` enters passive mode and searches for any parkable node with `state < Node::NO_FALLBACK` at its start price. Passing `fallback_cost` to `iterate(path, iterations, fallback_cost)` caps the primary search cost and falls back to passive parking (returning `FALLBACK_DIVERTED`) if the primary search fails without an input error.

### Error Enums

- **`Auction::Error`**: `SUCCESS`, `BIDDER_EMPTY`, `BIDDER_NOT_FOUND`, `BIDDER_MISMATCH`, `PRICE_NOT_FOUND`, `PRICE_BELOW_START`, `PRICE_ALREADY_EXIST`, `DURATION_NEGATIVE`.
- **`PathSearch::Error`**: `SUCCESS`, `FALLBACK_DIVERTED`, `COST_LIMIT_EXCEEDED`, `ITERATIONS_REACHED`, `PATH_EXTENDED`, `PATH_CONTRACTED`, `DESTINATION_DURATION_NEGATIVE`, `DESTINATION_NODE_INVALID`, `DESTINATION_NODE_NO_PARKING`, `DESTINATION_NODE_DUPLICATED`, `SOURCE_NODE_NOT_PROVIDED`, `SOURCE_NODE_INVALID`, `SOURCE_NODE_DISABLED`, `SOURCE_NODE_PRICE_INFINITE`, `CONFIG_AGENT_ID_EMPTY`, `CONFIG_COST_LIMIT_NON_POSITIVE`, `CONFIG_PRICE_INCREMENT_NON_POSITIVE`, `CONFIG_TIME_EXCHANGE_RATE_NON_POSITIVE`, `CONFIG_TRAVEL_TIME_MISSING`.
- **`PathSync::Error`**: `SUCCESS`, `REMAINING_DURATION_INFINITE`, `SOURCE_NODE_OUTBID`, `DESTINATION_NODE_NO_PARKING`, `VISIT_NODE_INVALID`, `VISIT_NODE_DISABLED`, `VISIT_DURATION_NEGATIVE`, `VISIT_PRICE_ALREADY_EXIST`, `VISIT_PRICE_LESS_THAN_START_PRICE`, `VISIT_BID_ALREADY_REMOVED`, `PATH_EMPTY`, `PATH_VISIT_DUPLICATED`, `PATH_CAUSES_CYCLE`, `PATH_ID_STALE`, `PATH_ID_MISMATCH`, `AGENT_ID_EMPTY`, `AGENT_ID_NOT_FOUND`, `PROGRESS_DECREASE_DENIED`, `PROGRESS_EXCEED_PATH_SIZE`, `PROGRESS_MIN_EXCEED_MAX`, `PROGRESS_RANGE_CONFLICT`.

## Requirements

- C++17 compiler (compiled with `-Wall -Wextra -Wpedantic -Wshadow`)
- CMake (`CMakeLists.txt` declares `cmake_minimum_required(VERSION 2.8.3)`, and requires C++17 support via `CMAKE_CXX_STANDARD 17`)
- `catkin` build tool (`find_package(catkin REQUIRED)` and `buildtool_depend` in `package.xml`)
- Boost headers (`find_package(Boost)` — uses `boost/geometry` and `boost/lockfree/queue.hpp`)
- GoogleTest (via `catkin_add_gtest` when `CATKIN_ENABLE_TESTING` is enabled)
- Optional (for `scripts/plot.py`): Python 3 with `numpy` and `matplotlib` (including `mpl_toolkits.mplot3d`; note the script calls `fig.gca(projection='3d')`)

## Build & Run

This repository is structured as a `catkin` package named `decentralized_path_auction`. Place or symlink it inside a catkin workspace `src/` directory, then build the library target (`decentralized_path_auction`):

```bash
# Using catkin_make
catkin_make --only-pkg-with-deps decentralized_path_auction

# Or using catkin tools
catkin build decentralized_path_auction
```

`CMakeLists.txt` installs:

- Library `decentralized_path_auction` to `${CATKIN_PACKAGE_LIB_DESTINATION}` / `${CATKIN_PACKAGE_BIN_DESTINATION}`
- Headers under `include/decentralized_path_auction/` to `${CATKIN_PACKAGE_INCLUDE_DESTINATION}`
- `scripts/plot.py` to `${CATKIN_PACKAGE_BIN_DESTINATION}`

To override the point dimensionality at compile time, define `DPA_NDIM` (defaults to `3`; the test suite passes 2D coordinates such as `Point{x, y}`, leaving the third coordinate at `0`).

### Visualizing Paths (`scripts/plot.py`)

`scripts/plot.py` plots 3D quiver diagrams of exported agent paths (with bid rank on the Z-axis) and optionally overlays graph edges:

```bash
python3 scripts/plot.py paths.csv -g graph.csv
```

The script expects CSV files with a header row matching the helpers in `test/`:

- `paths.csv` (see `save_paths` in `test/multi_path_search_test.cpp`): `agent_id, agent_idx, pos_x, pos_y, price, rank` (reads columns `1, 2, 3, 5`).
- `graph.csv` (see `save_graph` in `test/graph_test.cpp`): `src_pos_x, src_pos_y, dst_pos_x, dst_pos_y`.

Note that `multi_iterate` in `test/multi_path_search_test.cpp` defaults to `print = false`, so running the test binary does not automatically generate `paths.csv`.

## Usage

Minimal example building a graph, planning a path for agent `"A"`, committing it through `PathSync`, checking wait status, and advancing execution progress:

```cpp
#include <decentralized_path_auction/path_search.hpp>
#include <decentralized_path_auction/path_sync.hpp>

using namespace decentralized_path_auction;

int main() {
    Graph graph;
    NodePtr n0 = graph.insertNode({0, 0});
    NodePtr n1 = graph.insertNode({1, 0});
    NodePtr n2 = graph.insertNode({2, 0});

    n0->edges.push_back(n1);
    n1->edges.push_back(n0);
    n1->edges.push_back(n2);
    n2->edges.push_back(n1);

    PathSearch search({"A"});
    search.setDestinations({n2});

    Nodes src_candidates = {n0};
    Path path = {search.selectSource(src_candidates)};

    PathSearch::Error search_err = search.iterate(path, 100);
    if (search_err != PathSearch::SUCCESS) {
        return 1;
    }

    PathSync sync;
    size_t path_id = 0;
    if (sync.updatePath("A", path, path_id) != PathSync::SUCCESS) {
        return 1;
    }

    PathSync::WaitStatus status = sync.checkWaitStatus("A");
    if (status.error == PathSync::SOURCE_NODE_OUTBID) {
        path = {search.selectSource(src_candidates)};
    } else if (status.error == PathSync::SUCCESS && status.blocked_progress > 1) {
        sync.updateProgress("A", 1, status.blocked_progress - 1, path_id);
    }

    sync.removePath("A");
    return 0;
}
```

Pass `iterations = 0` to `PathSearch::iterate(path)` to step one pass at a time (returning `PATH_EXTENDED` or `PATH_CONTRACTED` until `SUCCESS`, `COST_LIMIT_EXCEEDED`, or an error). Use `search.iterate(path, iterations, fallback_cost)` to divert to a passive parkable node if the primary search cannot succeed within `fallback_cost`.

## Project Structure

| Path | Description |
| --- | --- |
| `CMakeLists.txt` | Catkin/CMake build, test target (`test_decentralized_path_auction`), and install rules. |
| `package.xml` | Catkin package manifest (`format="2"`). |
| `.clang-format` | Code formatting config (Google style, no tabs). |
| `.gitignore` | Ignores `build/`. |
| `include/decentralized_path_auction/graph.hpp` | `Point`, `Node`, `Visit`, `Path`, `NodeRTree`, and `Graph` declarations. |
| `include/decentralized_path_auction/auction.hpp` | `Auction`, `Auction::Bid`, `DenseId`, and `CycleVisit` declarations. |
| `include/decentralized_path_auction/path_search.hpp` | `PathSearch` and `PathSearch::Config` declarations. |
| `include/decentralized_path_auction/path_sync.hpp` | `PathSync`, `PathInfo`, and `WaitStatus` declarations. |
| `src/graph.cpp` | `NodeRTree` and `Graph` implementations. |
| `src/auction.cpp` | `Auction` bid operations, `detectCycle`, and `waitDuration` implementations. |
| `src/path_search.cpp` | `PathSearch` source selection, cost caching, pricing, and search iteration. |
| `src/path_sync.cpp` | `PathSync` validation, commit/rollback, progress claiming, and wait status checks. |
| `test/` | GoogleTest unit and multi-agent scenario tests (see [Testing](#testing)). |
| `scripts/plot.py` | Optional 3D Matplotlib visualization utility for exported path and graph CSVs. |

## Testing

When `CATKIN_ENABLE_TESTING` is enabled, `CMakeLists.txt` builds a single GoogleTest executable named `test_decentralized_path_auction` linked against `decentralized_path_auction`:

```bash
# With catkin_make
catkin_make run_tests_decentralized_path_auction
catkin_test_results

# With catkin tools
catkin run_tests decentralized_path_auction
catkin_test_results

# Run directly (or filter specific tests)
./devel/lib/decentralized_path_auction/test_decentralized_path_auction --gtest_filter=multi_path_search.*
```

| Test File | Suite | Cases | Coverage |
| --- | --- | --- | --- |
| `test/test.cpp` | — | — | GoogleTest `main` entry point. |
| `test/graph_test.cpp` | `graph` | 9 | Node insertion/removal, destruction and cycle breaking, move assignment, spatial lookup (`findNode`, `findNearestNode`, `findAnyNode`), `containsNode`, `Node::validate`; defines graph helpers (`make_pathway`, `print_graph`, `save_graph_dot`, `save_graph`). |
| `test/auction_test.cpp` | `auction` | 7 | Constructor/destructor link maintenance, `insertBid`, `removeBid`, `changeBid`, `getHigherBid`, and `getHighestBid` (with bidder exclusion). |
| `test/bid_chain_test.cpp` | `bid_chain` | 3 | `DenseId` allocation/recycling, `waitDuration` propagation, and `detectCycle` across single- and multi-auction topologies. |
| `test/path_sync_test.cpp` | `path_sync` | 8 | Move assignment, `updatePath` validation/staleness/conflicts, `updateProgress` (including repeated nodes), `removePath`, `clearPaths`, `checkWaitStatus` (including stationary blocks and external removals), and cycle rejection. |
| `test/single_path_search_test.cpp` | `single_path_search` | 12 | Destination/config/source validation, trivial paths, manual step-by-step iterations and cost-estimate reuse, passive paths, `fallback_cost` diversion, multiple destinations, `DISABLED` and `NO_FALLBACK` nodes, graph side effects, and directional edges; defines `make_test_graph`. |
| `test/multi_path_search_test.cpp` | `multi_path_search` | 22 | Multi-agent auction scenarios including head-on passing, cost/desperate fallbacks, cost limits, duplicate requests, following, dodging, waiting, passive pushing, aisle entry/exit blocking, destination/source auctions, wrap-around corridors, line pushing, and blocking fallbacks; defines `print_path`, `save_paths`, and `multi_iterate`. |

## Related Repositories

- [`wzli/DecentralizedPathAuctionPython`](https://github.com/wzli/DecentralizedPathAuctionPython)
- [`wzli/SwarmSim`](https://github.com/wzli/SwarmSim)
