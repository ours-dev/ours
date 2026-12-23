/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#include <elfload/binder.hpp>

#include <algorithm>
#include <ranges>
#include <string_view>
#include <type_traits>

#include <eftl/elf/dynamic_image.hpp>
#include <eftl/elf/parser.hpp>

namespace elfload {
using ours::Status;

namespace {
    /// Strongly typed x86-64 relocation kinds supported by this binder.
    ///
    /// Images are built `-fno-plt -z now`, so imported functions go through `GlobDat` (with
    /// `JumpSlot` accepted as equivalent under BIND_NOW). Anything else is refused rather than
    /// silently skipped so unapplied pointers fail loudly at load time.
    enum class RelaType : u32 {
        Abs64 = 1,
        GlobDat = 6,
        JumpSlot = 7,
        Relative = 8,
    };

    /// SHN_UNDEF: marks a symbol as imported rather than defined by this image.
    constexpr auto SHN_UNDEF = u16{0};

    [[nodiscard]]
    constexpr auto to_string_view(eftl::ByteRange const bytes) -> std::string_view {
        return std::string_view{reinterpret_cast<char const *>(bytes.data()), bytes.size()};
    }

    [[nodiscard]]
    constexpr auto parse_rela_type(u32 const raw) -> ustl::Option<RelaType> {
        switch (static_cast<RelaType>(raw)) {
            case RelaType::Abs64:
            case RelaType::GlobDat:
            case RelaType::JumpSlot:
            case RelaType::Relative:
                return ustl::some(static_cast<RelaType>(raw));
        }
        return ustl::NONE;
    }

    /// Whether |dynamic| declares |tag| at all, readable or not.
    template <typename Dynamic>
    [[nodiscard]]
    auto declares(Dynamic const &dynamic, eftl::elf::DynTag const tag) -> bool {
        return std::ranges::any_of(dynamic.entries(), [tag](auto const &entry) {
            return static_cast<i64>(entry.d_tag) == static_cast<i64>(tag);
        });
    }

    /// Writes a 64-bit relocation value at link-time address |r_offset| inside |importer|,
    /// rejecting any write that would fall outside `[image_base, image_base + span)`.
    [[nodiscard]]
    auto write_relocation(Image const &importer, u64 const r_offset, u64 const value) -> Status {
        if (ours::VirtAddr{r_offset} < importer.image_base) {
            return Status::OutOfRange;
        }
        auto const at = ours::VirtAddr{r_offset} - importer.image_base;
        if (at > importer.span || importer.span - at < sizeof(value)) {
            return Status::OutOfRange;
        }
        return importer.writer.write(importer.writer.context, at, &value, sizeof(value));
    }
} // namespace

auto Binder::from(Diagnostics const &diagnostics, Bytes const file, Image const &image) -> Result {
    auto binary = eftl::elf::Parser::parse_as<Traits>(file.data(), file.size());
    if (binary.is_err()) {
        diagnostics({.what = "the exporter is not an ELF this loader can read"});
        return ustl::err(Status::InvArgs);
    }

    auto const dynamic = binary->dynamic_image();
    if (dynamic.is_none()) {
        diagnostics({.what = "the exporter has no PT_DYNAMIC, so it exports nothing"});
        return ustl::err(Status::InvArgs);
    }

    auto const exports = dynamic->dynamic_symbols();
    if (exports.is_none()) {
        diagnostics({.what = "the exporter has no readable .dynsym"});
        return ustl::err(Status::InvArgs);
    }

    return ustl::ok(Binder(exports.value(), static_cast<u64>(image.base - image.image_base)));
}

auto Binder::resolve(std::string_view const name) const -> ustl::Option<u64> {
    for (usize index = 0; index < m_exports.size(); ++index) {
        auto const spelling = m_exports.symbol_name(index);
        if (spelling.is_none() || to_string_view(spelling.value()) != name) {
            continue;
        }
        auto const symbol = m_exports.symbol_at(index);
        if (symbol.is_none() || symbol->st_shndx == SHN_UNDEF) {
            continue;
        }
        return ustl::some(static_cast<u64>(symbol->st_value));
    }
    return ustl::NONE;
}

auto Binder::bind(Diagnostics const &diagnostics, Bytes const file, Image const &importer) const
    -> Status {
    auto binary = eftl::elf::Parser::parse_as<Traits>(file.data(), file.size());
    if (binary.is_err()) {
        diagnostics({.what = "the importer is not an ELF this loader can read"});
        return Status::InvArgs;
    }

    auto const dynamic = binary->dynamic_image();
    if (dynamic.is_none()) {
        return Status::Ok;
    }

    auto const relas = dynamic->dynamic_rela_table();
    auto const plt_relas = dynamic->dynamic_plt_rela_table();

    if (relas.is_none() && declares(dynamic.value(), eftl::elf::DynTag::Rela)) {
        diagnostics({.what = "the importer declares DT_RELA but it cannot be read"});
        return Status::InvArgs;
    }
    if (plt_relas.is_none() && declares(dynamic.value(), eftl::elf::DynTag::JmpRel)) {
        diagnostics({.what = "the importer declares DT_JMPREL but it cannot be read"});
        return Status::InvArgs;
    }
    if (declares(dynamic.value(), eftl::elf::DynTag::Rel)) {
        diagnostics({.what = "the importer declares DT_REL, which this binder does not apply"});
        return Status::Unsupported;
    }
    if (declares(dynamic.value(), eftl::elf::DynTag::Relr)) {
        diagnostics({.what = "the importer declares DT_RELR, which this binder does not apply"});
        return Status::Unsupported;
    }

    if (relas.is_none() && plt_relas.is_none()) {
        return Status::Ok;
    }

    auto const symbols = dynamic->dynamic_symbols();
    if (symbols.is_none()) {
        diagnostics({.what = "the importer has relocations but no readable .dynsym"});
        return Status::InvArgs;
    }

    auto const bias = static_cast<u64>(importer.base - importer.image_base);

    auto const resolve_value = [&](u32 const symbol_index,
                                   i64 const addend) -> ustl::Result<u64, Status> {
        auto const symbol = symbols->symbol_at(static_cast<usize>(symbol_index));
        auto const name = symbols->symbol_name(static_cast<usize>(symbol_index));
        if (symbol.is_none() || name.is_none()) {
            diagnostics({.what = "a relocation names a symbol that cannot be read",
                         .value = ustl::some(static_cast<u64>(symbol_index))});
            return ustl::err(Status::InvArgs);
        }

        auto const spelling = to_string_view(name.value());
        if (symbol->st_shndx != SHN_UNDEF) {
            return ustl::ok(bias + static_cast<u64>(symbol->st_value) + static_cast<u64>(addend));
        }

        auto const definition = resolve(spelling);
        if (definition.is_none()) {
            diagnostics(
                {.what = "imported, but the exporter does not define it", .name = spelling});
            return ustl::err(Status::NotFound);
        }

        auto const value = m_bias + definition.value() + static_cast<u64>(addend);
        diagnostics({.severity = Severity::Note,
                     .what = "bound",
                     .name = spelling,
                     .value = ustl::some(value)});
        return ustl::ok(value);
    };

    auto const apply = [&](auto const &table) -> Status {
        using Table = std::remove_cvref_t<decltype(table)>;

        for (usize index = 0; index < table.size(); ++index) {
            auto const entry = table.relocation_at(index);
            if (entry.is_none()) {
                diagnostics({.what = "a relocation entry cannot be read",
                             .value = ustl::some(static_cast<u64>(index))});
                return Status::InvArgs;
            }
            auto const &rela = entry.value();
            auto const raw_type = Table::type(rela);
            auto const kind = parse_rela_type(raw_type);
            if (kind.is_none()) {
                diagnostics({.what = "a relocation type this binder does not apply",
                             .value = ustl::some(static_cast<u64>(raw_type))});
                return Status::Unsupported;
            }

            u64 value = 0;
            if (kind.value() == RelaType::Relative) {
                value = bias + static_cast<u64>(rela.r_addend);
            } else {
                auto const resolved = resolve_value(Table::symbol_index(rela), rela.r_addend);
                if (resolved.is_err()) {
                    return resolved.unwrap_err();
                }
                value = resolved.unwrap();
            }

            if (auto const status =
                    write_relocation(importer, static_cast<u64>(rela.r_offset), value);
                status != Status::Ok) {
                diagnostics({.what = "a relocation could not be written",
                             .name = to_string(status),
                             .value = ustl::some(static_cast<u64>(rela.r_offset))});
                return status;
            }
        }
        return Status::Ok;
    };

    if (relas.is_some()) {
        if (auto const status = apply(relas.value()); status != Status::Ok) {
            return status;
        }
    }
    if (plt_relas.is_some()) {
        if (auto const status = apply(plt_relas.value()); status != Status::Ok) {
            return status;
        }
    }
    return Status::Ok;
}
} // namespace elfload
