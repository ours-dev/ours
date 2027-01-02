/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers

#ifndef USTL_BITFIELDS_HPP
#define USTL_BITFIELDS_HPP 1

#include <ustl/util/type_list.hpp>

#include <array>
#include <limits>
#include <tuple>
#include <type_traits>

#include <cstddef>
#include <cstdint>

namespace ustl {
namespace util {

    template <std::size_t Size>
    struct FixedString {
        char value[Size]{};

        constexpr FixedString(char const (&source)[Size]) {
            for (std::size_t index = 0; index < Size; ++index) {
                value[index] = source[index];
            }
        }

        constexpr auto operator==(FixedString const &) const -> bool = default;
    };

} // namespace util

namespace bitfields {

    template <auto Value>
    struct Id {
        static constexpr auto ID = Value;
    };

    template <std::size_t Value>
    struct Bits {
        static constexpr std::size_t BITS = Value;
    };

    template <std::size_t Value>
    struct StartBit {
        static constexpr std::size_t START_BIT = Value;
    };

    template <bool Value>
    struct Enable {
        static constexpr bool ENABLE = Value;
    };

    template <bool Value>
    struct Natural {
        static constexpr bool NATURAL = Value;
    };

    template <typename Value>
    struct Type {
        using ValueType = Value;
    };

    template <util::FixedString Value>
    struct Name {};

    template <typename Value>
    struct StorageUnit {
        using StorageUnitType = Value;
    };

    template <typename... Options>
    struct Field;

    namespace detail {

        inline constexpr std::size_t AUTOMATIC_START_BIT = std::numeric_limits<std::size_t>::max();

        /// Whether two options come from the same template, as `Bits<3>` and `Bits<1>` do.
        template <typename Left, typename Right>
        inline constexpr bool SAME_KIND = false;

        template <template <auto> typename Kind, auto Left, auto Right>
        inline constexpr bool SAME_KIND<Kind<Left>, Kind<Right>> = true;

        template <template <typename> typename Kind, typename Left, typename Right>
        inline constexpr bool SAME_KIND<Kind<Left>, Kind<Right>> = true;

        /// The first of |Options| of |Default|'s kind, |Default| if there is none.
        template <typename Default, typename... Options>
        using OptionOr = TypeAt<first_true({SAME_KIND<Options, Default>...}), Options..., Default>;

        template <typename T>
        inline constexpr bool IS_FIELD = false;

        template <typename... Options>
        inline constexpr bool IS_FIELD<Field<Options...>> = true;

        template <std::size_t NumFields>
        struct Layout {
            std::array<std::size_t, NumFields> start_bits{};
            std::size_t num_bits{};
            bool overlaps{};
        };

        /// Places the fields in order: each where it says, or else after the one before it. A
        /// disabled field takes no room.
        template <typename... Fields>
        consteval auto lay_out() -> Layout<sizeof...(Fields)> {
            Layout<sizeof...(Fields)> layout;
            std::size_t index = 0;
            template for (constexpr auto TAG: {std::type_identity<Fields>{}...}) {
                using Field = typename decltype(TAG)::type;
                auto const start =
                    Field::START_BIT == AUTOMATIC_START_BIT ? layout.num_bits : Field::START_BIT;
                layout.overlaps |= start < layout.num_bits;
                layout.start_bits[index++] = start;
                layout.num_bits = start + (Field::ENABLE ? Field::BITS : 0);
            }
            return layout;
        }

        template <typename... Fields>
        inline constexpr auto LAYOUT = lay_out<Fields...>();

        template <typename... Fields>
        consteval auto has_duplicate_ids() -> bool {
            // Each ID equals itself once, so any more matches are between two fields.
            std::size_t num_matches = 0;
            template for (constexpr auto ID: {Fields::ID...}) {
                num_matches += (std::size_t{ID == Fields::ID} + ... + 0);
            }
            return num_matches != sizeof...(Fields);
        }

        template <std::size_t Bits>
        struct DefaultStorage {
            using Type = std::conditional_t<
                Bits <= 8, std::uint8_t,
                std::conditional_t<Bits <= 16, std::uint16_t,
                                   std::conditional_t<Bits <= 32, std::uint32_t, std::uint64_t>>>;
        };

        template <typename Storage, typename... Fields>
        class BitFieldsImpl {
            using Self = BitFieldsImpl;

            static_assert((IS_FIELD<Fields> && ...), "BitFields accepts only Field descriptors");
            static_assert(!has_duplicate_ids<Fields...>(), "BitFields has duplicated field IDs");
            static_assert(!LAYOUT<Fields...>.overlaps,
                          "bit field start bit overlaps a preceding field");
            static_assert(std::is_integral_v<Storage> && std::is_unsigned_v<Storage>,
                          "BitFields storage must be an unsigned integer");

            template <auto Id>
            static consteval auto index_of() -> std::size_t {
                constexpr auto INDEX = first_true({Id == Fields::ID...});
                static_assert(INDEX < sizeof...(Fields), "bit field ID does not exist");
                return INDEX;
            }

            template <auto Id>
            using FieldFor = TypeAt<index_of<Id>(), Fields..., void>;

            template <auto Id>
            static constexpr std::size_t OFFSET_FOR = LAYOUT<Fields...>.start_bits[index_of<Id>()];

            static constexpr std::size_t STORAGE_BITS = std::numeric_limits<Storage>::digits;

            template <std::size_t Bits>
            static consteval auto mask() -> Storage {
                static_assert(Bits > 0 && Bits <= STORAGE_BITS,
                              "bit field does not fit in its storage unit");
                if constexpr (Bits == STORAGE_BITS) {
                    return ~Storage{0};
                } else {
                    return static_cast<Storage>((Storage{1} << Bits) - 1);
                }
            }

            template <typename Value>
            static constexpr auto encode(Value value) noexcept -> Storage {
                if constexpr (std::is_pointer_v<Value>) {
                    return static_cast<Storage>(reinterpret_cast<std::uintptr_t>(value));
                } else {
                    return static_cast<Storage>(value);
                }
            }

            template <typename Value>
            static constexpr auto decode(Storage value) noexcept -> Value {
                if constexpr (std::is_pointer_v<Value>) {
                    return reinterpret_cast<Value>(static_cast<std::uintptr_t>(value));
                } else {
                    return static_cast<Value>(value);
                }
            }

            template <auto Id>
            constexpr auto set_value(typename FieldFor<Id>::ValueType const &value) noexcept
                -> void {
                write_value<Id>(value_, value);
            }

            template <auto Id>
            constexpr auto
            set_value(typename FieldFor<Id>::ValueType const &value) volatile noexcept -> void {
                write_value<Id>(value_, value);
            }

            template <auto Id, typename StorageRef>
            static constexpr auto
            write_value(StorageRef &storage, typename FieldFor<Id>::ValueType const &value) noexcept
                -> void {
                using Field = FieldFor<Id>;
                if constexpr (Field::ENABLE) {
                    constexpr auto field_mask = mask<Field::BITS>();
                    constexpr auto offset = OFFSET_FOR<Id>;
                    static_assert(offset + Field::BITS <= STORAGE_BITS,
                                  "bit field does not fit in its storage unit");
                    constexpr auto shifted_mask = static_cast<Storage>(field_mask << offset);
                    if constexpr (Field::NATURAL) {
                        // The field's value is already positioned at its final bit
                        // offset (e.g. a page-aligned address) — mask it in place
                        // rather than shifting it into position.
                        auto const masked_value =
                            static_cast<Storage>(encode(value) & shifted_mask);
                        storage = static_cast<Storage>((storage & ~shifted_mask) | masked_value);
                    } else {
                        auto const masked_value = static_cast<Storage>(encode(value) & field_mask);
                        storage = static_cast<Storage>((storage & ~shifted_mask) |
                                                       (masked_value << offset));
                    }
                }
            }

          public:
            using StorageUnit = Storage;

            static constexpr std::size_t NUM_BITS = LAYOUT<Fields...>.num_bits;
            static constexpr std::size_t NUM_UNITS = 1;
            static_assert(NUM_BITS <= STORAGE_BITS, "bit fields span more than one storage unit");

            template <auto Id>
            static constexpr bool IsFieldEnabledV = FieldFor<Id>::ENABLE;

            template <auto Id>
            using ValueTypeOf = typename FieldFor<Id>::ValueType;

            constexpr BitFieldsImpl() = default;

            template <auto Id>
            constexpr auto set(ValueTypeOf<Id> const &value) noexcept -> Self & {
                set_value<Id>(value);
                return *this;
            }

            template <auto Id>
            constexpr auto set(ValueTypeOf<Id> const &value) volatile noexcept -> Self volatile & {
                set_value<Id>(value);
                return *this;
            }

            template <auto Id>
            constexpr auto get() const noexcept -> ValueTypeOf<Id> {
                return read_value<Id>(value_);
            }

            template <auto Id>
            constexpr auto get() const volatile noexcept -> ValueTypeOf<Id> {
                return read_value<Id>(value_);
            }

          private:
            template <auto Id, typename StorageRef>
            static constexpr auto read_value(StorageRef const &storage) noexcept
                -> ValueTypeOf<Id> {
                using Field = FieldFor<Id>;
                if constexpr (!Field::ENABLE) {
                    return {};
                } else {
                    constexpr auto offset = OFFSET_FOR<Id>;
                    constexpr auto field_mask = mask<Field::BITS>();
                    if constexpr (Field::NATURAL) {
                        constexpr auto shifted_mask = static_cast<Storage>(field_mask << offset);
                        return decode<ValueTypeOf<Id>>(
                            static_cast<Storage>(storage & shifted_mask));
                    } else {
                        return decode<ValueTypeOf<Id>>(
                            static_cast<Storage>((storage >> offset) & field_mask));
                    }
                }
            }

          public:
            template <auto Id>
            constexpr auto add(ValueTypeOf<Id> delta) volatile noexcept -> ValueTypeOf<Id> {
                using Field = FieldFor<Id>;
                static_assert(Field::BITS > 1 && std::is_arithmetic_v<ValueTypeOf<Id>>,
                              "add requires an arithmetic field wider than one bit");
                auto const old = get<Id>();
                set<Id>(static_cast<ValueTypeOf<Id>>(old + delta));
                return old;
            }

            template <auto Id>
            constexpr auto sub(ValueTypeOf<Id> delta) volatile noexcept -> ValueTypeOf<Id> {
                using Field = FieldFor<Id>;
                static_assert(Field::BITS > 1 && std::is_arithmetic_v<ValueTypeOf<Id>>,
                              "sub requires an arithmetic field wider than one bit");
                auto const old = get<Id>();
                set<Id>(static_cast<ValueTypeOf<Id>>(old - delta));
                return old;
            }

            template <typename Integer>
            constexpr auto into() const noexcept -> Integer {
                static_assert(std::is_integral_v<Integer> && sizeof(Integer) >= sizeof(Storage),
                              "target integer cannot represent this BitFields storage");
                return static_cast<Integer>(value_);
            }

            static constexpr auto from_raw(Storage raw) noexcept -> Self {
                Self result;
                result.value_ = raw;
                return result;
            }

          private:
            Storage value_{};
        };

        template <typename... Args>
        struct MakeBitFields {
            using Storage = typename DefaultStorage<LAYOUT<Args...>.num_bits>::Type;
            using Type = BitFieldsImpl<Storage, Args...>;
        };

        template <typename Storage, typename... Fields>
        struct MakeBitFields<StorageUnit<Storage>, std::tuple<Fields...>> {
            using Type = BitFieldsImpl<Storage, Fields...>;
        };

    } // namespace detail

    template <typename... Options>
    struct Field {
        static_assert((detail::SAME_KIND<Options, Id<0>> || ...), "each Field needs an Id option");

        using ValueType = typename detail::OptionOr<Type<std::size_t>, Options...>::ValueType;
        static constexpr auto ID = detail::OptionOr<Id<std::size_t{0}>, Options...>::ID;
        static constexpr std::size_t BITS = detail::OptionOr<Bits<1>, Options...>::BITS;
        static constexpr std::size_t START_BIT =
            detail::OptionOr<StartBit<detail::AUTOMATIC_START_BIT>, Options...>::START_BIT;
        static constexpr bool ENABLE = detail::OptionOr<Enable<true>, Options...>::ENABLE;
        static constexpr bool NATURAL = detail::OptionOr<Natural<false>, Options...>::NATURAL;

        static_assert(BITS > 0, "a bit field must contain at least one bit");
    };

    // Convenience alias for the common case where a field's Id (typically an
    // enum whose value is the bit's position, e.g. `Cr0Bits::Wp = 16`) already
    // says where the field starts — StartBit doesn't need to be repeated as a
    // separate literal that can drift out of sync with it. Defaults to a
    // single boolean flag bit; pass Bits/ValueType/IsNatural for wider or
    // differently-typed fields (e.g. `FieldAt<Cr3Bits::PageTableAddress, 40,
    // std::size_t, /*IsNatural=*/true>`).
    template <auto Id, std::size_t Bits = 1, typename ValueType = bool, bool IsNatural = false>
    using FieldAt = Field<bitfields::Id<Id>, bitfields::Bits<Bits>,
                          bitfields::StartBit<static_cast<std::size_t>(Id)>,
                          bitfields::Type<ValueType>, bitfields::Natural<IsNatural>>;

    template <typename... Args>
    using BitFields = typename detail::MakeBitFields<Args...>::Type;

} // namespace bitfields

using bitfields::BitFields;
using bitfields::Field;
using bitfields::FieldAt;

} // namespace ustl

#endif // USTL_BITFIELDS_HPP
