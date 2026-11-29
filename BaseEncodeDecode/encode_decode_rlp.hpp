// SPDX-License-Identifier: MIT
// Copyright (c) 2024 Saxon Nicholls

//
//  encode_decode_rlp.hpp
//  BaseEncodeDecode
//
//  RLP, Ethereum's Recursive Length Prefix: the byte encoding of transactions,
//  blocks and the things hashed to make an account's address or a contract's.
//  Include it explicitly:
//
//      #include "encode_decode_rlp.hpp"
//
//      // An EIP-1559 transaction's fields, each encoded, then wrapped as a list
//      Binary payload = RlpEncodeList({RlpEncodeUint(1),            // chain id
//                                      RlpEncodeUint(7),            // nonce
//                                      RlpEncodeString(to),         // 20 bytes
//                                      RlpEncodeBigUint(value)});   // big-endian
//
//      RlpItem item = RlpDecode(payload);       // strict: throws on anything
//      uint64_t nonce = item.items[1].AsUint(); // that is not canonical RLP
//
//  The whole of RLP is one rule applied recursively. An item is either a byte
//  string or a list of items:
//
//      a single byte below 0x80                 is itself
//      a string of 0 to 55 bytes                is 0x80 + length, then the bytes
//      a longer string                          is 0xb7 + (bytes in the length),
//                                               the length big-endian, the bytes
//      a list whose items encode to 0-55 bytes  is 0xc0 + that length, the items
//      a longer list                            is 0xf7 + (bytes in the length),
//                                               the length big-endian, the items
//
//  RLP has no numbers. Ethereum writes an unsigned integer as its big-endian
//  bytes with no leading zero, so zero is the empty string (0x80), not 0x00.
//  RlpEncodeUint and RlpEncodeBigUint do that; RlpItem::AsUint reads it back.
//
//  Decoding is where implementations go wrong, and it matters: two encodings
//  of one transaction have two hashes. Every value has exactly one encoding,
//  and RlpDecode accepts only that one. It throws std::invalid_argument for
//
//   * a single byte below 0x80 written with a prefix (0x81 0x05);
//   * a long-form length used for 55 bytes or fewer, or one with a leading
//     zero byte, or one of more than eight bytes;
//   * a length that runs past the end of the input, anywhere in the nesting;
//   * bytes left over after the item (RlpDecodePrefix reads one item and
//     says how long it was, for a stream of items);
//   * nesting deeper than max_depth (a few bytes of 0xc1 0xc1 0xc1 ... would
//     otherwise recurse until the stack ran out);
//
//  and AsUint throws for a list, a leading zero byte, or more than 8 bytes.
//
//  Two ways to encode, giving the same bytes:
//
//   * functions that return encoded bytes (RlpEncodeString, RlpEncodeUint,
//     RlpEncodeBigUint, RlpEncodeList), composed by hand as above. This is
//     the natural form for a transaction, whose shape is known;
//   * a tree, RlpItem, built with RlpItem::String / Uint / List and encoded
//     with RlpEncode. This is what RlpDecode returns.
//
//  Everything is constexpr: an encoding can be a static_assert.
//
//  Not here: Ethereum's typed-transaction envelope (EIP-2718's leading type
//  byte is not RLP), hashing (Keccak-256 is snicholls-core's) and signing
//  (snicholls-crypto's).
//

#ifndef encode_decode_rlp_hpp
#define encode_decode_rlp_hpp

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "encode_decode_base_whatever.hpp" // for Binary

namespace snicholls {

    // The default limit on how deeply lists may nest when decoding: a list
    // inside a list is two deep. Ethereum's own structures nest three or four.
    inline constexpr size_t RlpDefaultMaxDepth = 64;

    namespace detail {

        // The big-endian bytes of a length or an integer, with no leading zero:
        // nothing at all for zero.
        constexpr Binary RlpMinimalBigEndian(uint64_t value) {
            Binary out;
            for (int shift = 56; shift >= 0; shift -= 8) {
                const auto byte = static_cast<uint8_t>(value >> shift);
                if (byte != 0 || !out.empty()) {
                    out.push_back(byte);
                }
            }
            return out;
        }

        // The prefix of a payload of `size` bytes: `shortBase` + size up to 55,
        // otherwise `shortBase` + 55 + the number of length bytes, then the length.
        constexpr void RlpAppendHeader(Binary& out, uint8_t shortBase, size_t size) {
            if (size <= 55) {
                out.push_back(static_cast<uint8_t>(shortBase + size));
                return;
            }
            const Binary length = RlpMinimalBigEndian(size);
            out.push_back(static_cast<uint8_t>(shortBase + 55 + length.size()));
            out.insert(out.end(), length.begin(), length.end());
        }

    } // namespace detail

    // The encoding of a byte string.
    constexpr Binary RlpEncodeString(std::span<const uint8_t> bytes) {
        Binary out;
        if (bytes.size() == 1 && bytes[0] < 0x80) {
            out.push_back(bytes[0]);
            return out;
        }
        out.reserve(bytes.size() + 9);
        detail::RlpAppendHeader(out, 0x80, bytes.size());
        out.insert(out.end(), bytes.begin(), bytes.end());
        return out;
    }

    // The encoding of text, as its bytes.
    constexpr Binary RlpEncodeString(std::string_view text) {
        Binary bytes;
        bytes.reserve(text.size());
        for (const char c : text) {
            bytes.push_back(static_cast<uint8_t>(c));
        }
        return RlpEncodeString(std::span<const uint8_t>(bytes));
    }

    // The encoding of an unsigned integer given as big-endian bytes of any
    // length (a 32-byte balance, say): leading zero bytes are dropped first,
    // so zero, however long, is the empty string.
    constexpr Binary RlpEncodeBigUint(std::span<const uint8_t> bigEndian) {
        size_t skip = 0;
        while (skip < bigEndian.size() && bigEndian[skip] == 0) {
            ++skip;
        }
        return RlpEncodeString(bigEndian.subspan(skip));
    }

    // The encoding of an unsigned integer.
    constexpr Binary RlpEncodeUint(uint64_t value) {
        const Binary bytes = detail::RlpMinimalBigEndian(value);
        return RlpEncodeString(std::span<const uint8_t>(bytes));
    }

    // The encoding of a list, from the encodings of its items in order.
    constexpr Binary RlpEncodeList(std::span<const Binary> encodedItems) {
        size_t payload = 0;
        for (const Binary& item : encodedItems) {
            payload += item.size();
        }
        Binary out;
        out.reserve(payload + 9);
        detail::RlpAppendHeader(out, 0xc0, payload);
        for (const Binary& item : encodedItems) {
            out.insert(out.end(), item.begin(), item.end());
        }
        return out;
    }

    constexpr Binary RlpEncodeList(std::initializer_list<Binary> encodedItems) {
        return RlpEncodeList(std::span<const Binary>(encodedItems.begin(), encodedItems.size()));
    }

    // An RLP value: a byte string (`bytes`) or a list (`items`).
    struct RlpItem {
        bool isList = false;
        Binary bytes;               // the string's bytes; empty for a list
        std::vector<RlpItem> items; // the list's items; empty for a string

        static constexpr RlpItem String(std::span<const uint8_t> value) {
            RlpItem item;
            item.bytes.assign(value.begin(), value.end());
            return item;
        }

        static constexpr RlpItem String(std::string_view text) {
            RlpItem item;
            for (const char c : text) {
                item.bytes.push_back(static_cast<uint8_t>(c));
            }
            return item;
        }

        // An unsigned integer, as Ethereum writes one: no leading zero, and
        // zero as the empty string.
        static constexpr RlpItem Uint(uint64_t value) {
            RlpItem item;
            item.bytes = detail::RlpMinimalBigEndian(value);
            return item;
        }

        static constexpr RlpItem BigUint(std::span<const uint8_t> bigEndian) {
            size_t skip = 0;
            while (skip < bigEndian.size() && bigEndian[skip] == 0) {
                ++skip;
            }
            return String(bigEndian.subspan(skip));
        }

        static constexpr RlpItem List(std::vector<RlpItem> values = {}) {
            RlpItem item;
            item.isList = true;
            item.items = std::move(values);
            return item;
        }

        // This string as an unsigned integer. Throws std::invalid_argument for
        // a list, for a leading zero byte (not the one encoding of the number)
        // and for more than eight bytes.
        constexpr uint64_t AsUint() const {
            if (isList) {
                throw std::invalid_argument("RlpItem::AsUint: the item is a list");
            }
            if (bytes.size() > 8) {
                throw std::invalid_argument("RlpItem::AsUint: the integer does not fit in 64 bits");
            }
            if (!bytes.empty() && bytes[0] == 0) {
                throw std::invalid_argument("RlpItem::AsUint: an integer has no leading zero byte");
            }
            uint64_t value = 0;
            for (const uint8_t byte : bytes) {
                value = (value << 8) | byte;
            }
            return value;
        }

        constexpr bool operator==(const RlpItem&) const = default;
    };

    // The encoding of a value.
    constexpr Binary RlpEncode(const RlpItem& item) {
        if (!item.isList) {
            return RlpEncodeString(std::span<const uint8_t>(item.bytes));
        }
        std::vector<Binary> encoded;
        encoded.reserve(item.items.size());
        for (const RlpItem& child : item.items) {
            encoded.push_back(RlpEncode(child));
        }
        return RlpEncodeList(std::span<const Binary>(encoded));
    }

    namespace detail {

        // Reads the item at the front of `in`, which must be canonical, and
        // advances `in` past it.
        constexpr RlpItem RlpDecodeItem(std::span<const uint8_t>& in, size_t depthLeft) {
            if (in.empty()) {
                throw std::invalid_argument("RlpDecode: the input ends where an item should begin");
            }
            const uint8_t prefix = in[0];
            if (prefix < 0x80) {
                RlpItem item;
                item.bytes.push_back(prefix);
                in = in.subspan(1);
                return item;
            }
            const bool isList = prefix >= 0xc0;
            const uint8_t shortBase = isList ? 0xc0 : 0x80;
            size_t headerSize = 1;
            uint64_t payloadSize = 0;
            if (prefix <= shortBase + 55) {
                payloadSize = static_cast<uint64_t>(prefix - shortBase);
            } else {
                const size_t lengthBytes = static_cast<size_t>(prefix - shortBase - 55); // 1 to 8
                if (in.size() < 1 + lengthBytes) {
                    throw std::invalid_argument("RlpDecode: the input ends inside a length");
                }
                if (in[1] == 0) {
                    throw std::invalid_argument("RlpDecode: a length has a leading zero byte");
                }
                for (size_t i = 0; i < lengthBytes; ++i) {
                    payloadSize = (payloadSize << 8) | in[1 + i];
                }
                if (payloadSize <= 55) {
                    throw std::invalid_argument("RlpDecode: the long form is used for a length of 55 or less");
                }
                headerSize = 1 + lengthBytes;
            }
            if (payloadSize > in.size() - headerSize) {
                throw std::invalid_argument("RlpDecode: an item is longer than the input that holds it");
            }
            std::span<const uint8_t> payload = in.subspan(headerSize, static_cast<size_t>(payloadSize));
            in = in.subspan(headerSize + static_cast<size_t>(payloadSize));

            RlpItem item;
            if (!isList) {
                if (payload.size() == 1 && payload[0] < 0x80) {
                    throw std::invalid_argument("RlpDecode: a single byte below 0x80 is written with a prefix");
                }
                item.bytes.assign(payload.begin(), payload.end());
                return item;
            }
            if (depthLeft == 0) {
                throw std::invalid_argument("RlpDecode: lists are nested too deeply");
            }
            item.isList = true;
            while (!payload.empty()) {
                item.items.push_back(RlpDecodeItem(payload, depthLeft - 1));
            }
            return item;
        }

    } // namespace detail

    // The value `encoded` holds. Strict: throws std::invalid_argument unless
    // `encoded` is exactly one item in its one canonical encoding (see the
    // top of this file).
    constexpr RlpItem RlpDecode(std::span<const uint8_t> encoded, size_t maxDepth = RlpDefaultMaxDepth) {
        RlpItem item = detail::RlpDecodeItem(encoded, maxDepth);
        if (!encoded.empty()) {
            throw std::invalid_argument("RlpDecode: bytes follow the item");
        }
        return item;
    }

    // The first item of `encoded` and how many bytes it took, for input that
    // is one item after another. Strict in the same way about that item.
    struct RlpPrefix {
        RlpItem item;
        size_t consumed = 0;
    };

    constexpr RlpPrefix RlpDecodePrefix(std::span<const uint8_t> encoded, size_t maxDepth = RlpDefaultMaxDepth) {
        std::span<const uint8_t> rest = encoded;
        RlpPrefix result;
        result.item = detail::RlpDecodeItem(rest, maxDepth);
        result.consumed = encoded.size() - rest.size();
        return result;
    }

} // namespace snicholls

#endif /* encode_decode_rlp_hpp */
