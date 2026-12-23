/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
//
// Model-based property test for ours_btreefs: compares randomized sequences of
// committed transactions, aborted transactions, overwrites, removals, reopen, and
// range scans against an oracle std::map<Key, u64>.
#include <ours/status.hpp>

#include <array>
#include <map>
#include <span>
#include <sstream>
#include <string>
#include <vector>

#include <cstring>

#include <gtest/gtest.h>
#include <ours_btreefs/ours_btreefs.hpp>
#include <pbt/pbt.hpp>

namespace {
using ours::Status;
using ours_btreefs::BLOCK_BYTES;
using ours_btreefs::ItemType;
using ours_btreefs::Key;
using ours_btreefs::Value;
using ours_btreefs::Volume;

constexpr auto VOLUME_BLOCKS = u64{128};
constexpr auto BITMAP_BLOCKS = u32{1};

class FakeDevice final {
  public:
    explicit FakeDevice(u64 const blocks) : m_blocks(blocks) {}

    auto read_block(u64 const index, std::span<u8> bytes) -> Status {
        if (bytes.size() != BLOCK_BYTES || index >= m_blocks.size()) {
            return Status::OutOfRange;
        }
        std::memcpy(bytes.data(), m_blocks[index].data(), BLOCK_BYTES);
        return Status::Ok;
    }

    auto write_block(u64 const index, std::span<u8 const> bytes) -> Status {
        if (bytes.size() != BLOCK_BYTES || index >= m_blocks.size()) {
            return Status::OutOfRange;
        }
        std::memcpy(m_blocks[index].data(), bytes.data(), BLOCK_BYTES);
        return Status::Ok;
    }

  private:
    std::vector<std::array<u8, BLOCK_BYTES>> m_blocks;
};

struct Op final {
    enum class Kind : u8 {
        Insert,
        Update,
        Remove,
        AbortInsert,
        Reopen,
        ScanFrom,
    };

    Kind kind;
    u64 object;
    u64 offset;
    u64 marker;
};

auto key_of(u64 const object, u64 const offset) -> Key {
    return Key{.object = object, .type = ItemType::Data, .offset = offset};
}

auto value_of(u64 const marker) -> Value {
    auto value = Value{};
    ours_btreefs::encode_data_value(value, marker);
    return value;
}

auto format_op(Op const &op) -> std::string {
    std::ostringstream out;
    if (op.kind == Op::Kind::Insert) {
        out << "Insert(obj=" << op.object << ", off=" << op.offset << ", val=" << op.marker << ")";
    } else if (op.kind == Op::Kind::Update) {
        out << "Update(obj=" << op.object << ", off=" << op.offset << ", val=" << op.marker << ")";
    } else if (op.kind == Op::Kind::Remove) {
        out << "Remove(obj=" << op.object << ", off=" << op.offset << ")";
    } else if (op.kind == Op::Kind::AbortInsert) {
        out << "AbortInsert(obj=" << op.object << ", off=" << op.offset << ", val=" << op.marker
            << ")";
    } else if (op.kind == Op::Kind::Reopen) {
        out << "Reopen()";
    } else {
        out << "ScanFrom(obj=" << op.object << ", off=" << op.offset << ")";
    }
    return out.str();
}

auto check_model_equivalence(FakeDevice &device, Volume const &volume,
                             std::map<Key, u64> const &model) -> pbt::Outcome {
    // Full scan from key 0 must produce the exact sorted key/value sequence of
    // the oracle map.
    std::vector<std::pair<Key, u64>> actual;
    auto const status =
        ours_btreefs::scan(device, volume, Key{.object = 0, .type = ItemType::Inode, .offset = 0},
                           [&](Key const &k, Value const &v) {
                               actual.emplace_back(k, ours_btreefs::decode_data_value(v));
                               return true;
                           });
    if (status != Status::Ok) {
        return pbt::Outcome::fail("full scan failed with status");
    }
    if (actual.size() != model.size()) {
        return pbt::Outcome::fail("entry count mismatch: sut=" + std::to_string(actual.size()) +
                                  ", model=" + std::to_string(model.size()));
    }
    auto idx = usize{0};
    for (auto const &[k, expected]: model) {
        if (!(actual[idx].first == k) || actual[idx].second != expected) {
            return pbt::Outcome::fail("entry mismatch at sorted index " + std::to_string(idx));
        }
        ++idx;
    }
    return pbt::Outcome::pass();
}

TEST(BtreefsPbt, RandomizedTransactionsMatchStdMapOracle) {
    // Default 40 iterations of up to 45 ops runs in <0.5s in host_tests while
    // exercising splits, overwrites, borrows/merges, aborts, and reopen; scale
    // up via OURS_PBT_ITERS for deep exploration.
    auto const config = pbt::Config::from_env(/*default_iterations=*/40);

    auto const report = pbt::check_state_machine<Op>(
        "BtreefsVsStdMap", config,
        [](pbt::Rng &rng) {
            auto const steps = static_cast<usize>(rng.range(10, 45));
            // Keep key domain compact enough to provoke frequent overwrites,
            // removals of existing keys, and leaf splits.
            auto const max_obj = rng.range(1, 6);
            auto const max_off = rng.range(4, 24);
            std::vector<Op> ops;
            ops.reserve(steps);
            for (auto i = usize{0}; i < steps; ++i) {
                auto const roll = rng.range(0, 99);
                auto kind = Op::Kind::Insert;
                if (roll < 35) {
                    kind = Op::Kind::Insert;
                } else if (roll < 55) {
                    kind = Op::Kind::Update;
                } else if (roll < 78) {
                    kind = Op::Kind::Remove;
                } else if (roll < 88) {
                    kind = Op::Kind::AbortInsert;
                } else if (roll < 94) {
                    kind = Op::Kind::ScanFrom;
                } else {
                    kind = Op::Kind::Reopen;
                }
                ops.push_back(Op{
                    .kind = kind,
                    .object = rng.range(1, max_obj),
                    .offset = rng.range(0, max_off),
                    .marker = rng.next_u64(),
                });
            }
            return ops;
        },
        [](std::span<Op const> const ops) -> pbt::Outcome {
            FakeDevice device(VOLUME_BLOCKS);
            if (auto const st = ours_btreefs::format(device, VOLUME_BLOCKS, BITMAP_BLOCKS);
                st != Status::Ok) {
                return pbt::Outcome::fail("format failed");
            }
            auto opened = ours_btreefs::open(device);
            if (opened.is_err()) {
                return pbt::Outcome::fail("initial open failed");
            }
            auto volume = opened.unwrap();
            std::map<Key, u64> model;

            for (auto step = usize{0}; step < ops.size(); ++step) {
                auto const &op = ops[step];
                auto const key = key_of(op.object, op.offset);

                if (op.kind == Op::Kind::Insert) {
                    auto tx = ours_btreefs::Transaction(device, volume);
                    auto const st = ours_btreefs::insert(tx, key, value_of(op.marker));
                    auto const existed = model.contains(key);
                    if (existed) {
                        if (st != Status::AlreadyExists && st != Status::NoSpace) {
                            return pbt::Outcome::fail(
                                "insert of existing key did not return AlreadyExists at step " +
                                std::to_string(step));
                        }
                    } else if (st == Status::NoSpace) {
                        // Volume full is a legitimate error; uncommitted tx
                        // must leave committed tree untouched.
                        continue;
                    } else if (st != Status::Ok) {
                        return pbt::Outcome::fail("insert failed at step " + std::to_string(step));
                    } else {
                        if (auto const cst = tx.commit(); cst != Status::Ok) {
                            return pbt::Outcome::fail("commit failed at step " +
                                                      std::to_string(step));
                        }
                        model[key] = op.marker;
                    }
                } else if (op.kind == Op::Kind::Update) {
                    auto tx = ours_btreefs::Transaction(device, volume);
                    auto const st = ours_btreefs::update(tx, key, value_of(op.marker));
                    auto const existed = model.contains(key);
                    if (!existed) {
                        if (st != Status::NotFound && st != Status::NoSpace) {
                            return pbt::Outcome::fail(
                                "update of missing key did not return NotFound at step " +
                                std::to_string(step));
                        }
                    } else if (st == Status::NoSpace) {
                        continue;
                    } else if (st != Status::Ok) {
                        return pbt::Outcome::fail("update failed at step " + std::to_string(step));
                    } else {
                        if (auto const cst = tx.commit(); cst != Status::Ok) {
                            return pbt::Outcome::fail("update commit failed at step " +
                                                      std::to_string(step));
                        }
                        model[key] = op.marker;
                    }
                } else if (op.kind == Op::Kind::Remove) {
                    auto tx = ours_btreefs::Transaction(device, volume);
                    auto const st = ours_btreefs::remove(tx, key);
                    auto const existed = model.contains(key);
                    if (!existed) {
                        if (st != Status::NotFound) {
                            return pbt::Outcome::fail(
                                "remove of missing key did not return NotFound at step " +
                                std::to_string(step));
                        }
                    } else {
                        if (st != Status::Ok) {
                            return pbt::Outcome::fail("remove of existing key failed at step " +
                                                      std::to_string(step));
                        }
                        if (auto const cst = tx.commit(); cst != Status::Ok) {
                            return pbt::Outcome::fail("remove commit failed at step " +
                                                      std::to_string(step));
                        }
                        model.erase(key);
                    }
                } else if (op.kind == Op::Kind::AbortInsert) {
                    // Mutate inside a transaction and drop it without commit:
                    // committed tree and superblock must remain unchanged.
                    auto tx = ours_btreefs::Transaction(device, volume);
                    auto _ = ours_btreefs::insert(tx, key, value_of(op.marker)); // discard tx
                } else if (op.kind == Op::Kind::Reopen) {
                    auto reopened = ours_btreefs::open(device);
                    if (reopened.is_err()) {
                        return pbt::Outcome::fail("reopen failed at step " + std::to_string(step));
                    }
                    volume = reopened.unwrap();
                } else {
                    std::vector<std::pair<Key, u64>> got;
                    auto const st =
                        ours_btreefs::scan(device, volume, key, [&](Key const &k, Value const &v) {
                            got.emplace_back(k, ours_btreefs::decode_data_value(v));
                            return true;
                        });
                    if (st != Status::Ok) {
                        return pbt::Outcome::fail("scan failed at step " + std::to_string(step));
                    }
                    std::vector<std::pair<Key, u64>> want;
                    for (auto it = model.lower_bound(key); it != model.end(); ++it) {
                        want.emplace_back(it->first, it->second);
                    }
                    if (got.size() != want.size()) {
                        return pbt::Outcome::fail("range scan size mismatch at step " +
                                                  std::to_string(step));
                    }
                    for (auto i = usize{0}; i < got.size(); ++i) {
                        if (!(got[i].first == want[i].first) || got[i].second != want[i].second) {
                            return pbt::Outcome::fail("range scan entry mismatch at step " +
                                                      std::to_string(step));
                        }
                    }
                }

                // Point lookup check on the target key after every step.
                Value found{};
                auto const lst = ours_btreefs::lookup(device, volume, key, found);
                auto const it = model.find(key);
                if (it == model.end()) {
                    if (lst != Status::NotFound) {
                        return pbt::Outcome::fail("lookup found absent key at step " +
                                                  std::to_string(step));
                    }
                } else {
                    if (lst != Status::Ok || ours_btreefs::decode_data_value(found) != it->second) {
                        return pbt::Outcome::fail("lookup mismatch for present key at step " +
                                                  std::to_string(step));
                    }
                }
            }

            return check_model_equivalence(device, volume, model);
        },
        format_op);

    EXPECT_TRUE(report.passed) << report.summary();
}

} // namespace
