// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "shader_recompiler/info_serialize.h"

#include <cstring>
#include <optional>
#include <stdexcept>
#include <type_traits>

#include "common/aggregate_field_count.h"

namespace Shader {
namespace {

// Every field of Info and of the structs it holds is listed in the Visit functions below. A
// struct that grows a field has to list it there too, and bump PrecompiledInfosMagic
// (vk_pipeline_cache.cpp): these member counts fail the build on every compiler until the count
// is updated, and CountVisitedInfoFields lets a test check that each Visit function lists that
// many fields. A count misses a field replaced by another of the same count: compare the lists
// with the structs then too.
static_assert(Common::AggregateFieldCount<Info> == 98,
              "Shader::Info changed: list the new fields in VisitInfo, then update this count");
static_assert(Common::AggregateFieldCount<ConstantBufferDescriptor> == 2 &&
                  Common::AggregateFieldCount<StorageBufferDescriptor> == 7 &&
                  Common::AggregateFieldCount<TextureBufferDescriptor> == 10 &&
                  Common::AggregateFieldCount<ImageBufferDescriptor> == 9 &&
                  Common::AggregateFieldCount<TextureDescriptor> == 16 &&
                  Common::AggregateFieldCount<ImageDescriptor> == 13,
              "A Shader::Info descriptor changed: list the new fields in its Visit function below, "
              "then update these counts");
static_assert(Common::AggregateFieldCount<StorageWriteExtent> == 8,
              "StorageWriteExtent changed: list the new fields in VisitWriteExtent below");
static_assert(Common::AggregateFieldCount<VaryingState> == 1,
              "VaryingState changed: write and read the new fields with its mask below");

// The sizes on 64-bit MSVC, which the counts above replace as the check (kept: a size that
// changes with the same count is a member whose type changed).
#if defined(_MSC_VER) && defined(_WIN64)
static_assert(sizeof(Info) == 7384,
              "Shader::Info changed: list the new fields in VisitInfo, then update this size");
// The descriptors are held in vectors, so a field they grow does not change sizeof(Info).
static_assert(sizeof(ConstantBufferDescriptor) == 8 && sizeof(StorageBufferDescriptor) == 84 &&
                  sizeof(TextureBufferDescriptor) == 40 && sizeof(ImageBufferDescriptor) == 28 &&
                  sizeof(TextureDescriptor) == 48 && sizeof(ImageDescriptor) == 48,
              "A Shader::Info descriptor changed: list the new fields in its Visit function below, "
              "then update these sizes and PrecompiledInfosMagic (vk_pipeline_cache.cpp)");
static_assert(sizeof(StorageWriteExtent) == 60,
              "StorageWriteExtent changed: list the new fields in VisitWriteExtent below");
#endif

struct Writer {
    std::vector<u8>& out;

    template <typename T>
        requires(std::is_arithmetic_v<T> || std::is_enum_v<T>)
    void operator()(const T& value) {
        const auto* const bytes = reinterpret_cast<const u8*>(&value);
        out.insert(out.end(), bytes, bytes + sizeof(T));
    }
    template <typename T, size_t N>
    void operator()(const std::array<T, N>& values) {
        for (const T& value : values) {
            (*this)(value);
        }
    }
    template <typename T>
    void operator()(const std::optional<T>& value) {
        (*this)(static_cast<u8>(value.has_value()));
        if (value) {
            (*this)(*value);
        }
    }
    template <size_t N>
    void operator()(const std::bitset<N>& bits) {
        for (size_t word = 0; word < (N + 63) / 64; ++word) {
            u64 value = 0;
            for (size_t bit = 0; bit < 64 && word * 64 + bit < N; ++bit) {
                value |= u64{bits[word * 64 + bit]} << bit;
            }
            (*this)(value);
        }
    }
    void operator()(const VaryingState& state) {
        (*this)(state.mask);
    }
    template <typename K, typename V>
    void operator()(const std::map<K, V>& map) {
        (*this)(static_cast<u32>(map.size()));
        for (const auto& [key, value] : map) {
            (*this)(key);
            (*this)(value);
        }
    }
    void operator()(const std::vector<std::vector<u32>>& lists) {
        (*this)(static_cast<u32>(lists.size()));
        for (const auto& list : lists) {
            (*this)(static_cast<u32>(list.size()));
            for (const u32 value : list) {
                (*this)(value);
            }
        }
    }
    template <typename Container>
        requires requires(const Container& c) { c.begin()->operator<=>(*c.begin()); }
    void operator()(const Container& descriptors) {
        (*this)(static_cast<u32>(descriptors.size()));
        for (const auto& descriptor : descriptors) {
            VisitDescriptor(*this, descriptor);
        }
    }
    template <typename Descriptor>
    static void VisitDescriptor(Writer& io, const Descriptor& descriptor);
};

struct Reader {
    std::span<const u8>& in;

    template <typename T>
        requires(std::is_arithmetic_v<T> || std::is_enum_v<T>)
    void operator()(T& value) {
        if (in.size() < sizeof(T)) {
            throw std::out_of_range{"shader info"};
        }
        std::memcpy(&value, in.data(), sizeof(T));
        in = in.subspan(sizeof(T));
    }
    template <typename T, size_t N>
    void operator()(std::array<T, N>& values) {
        for (T& value : values) {
            (*this)(value);
        }
    }
    template <typename T>
    void operator()(std::optional<T>& value) {
        u8 present{};
        (*this)(present);
        if (present > 1) {
            throw std::out_of_range{"shader info"};
        }
        if (present == 0) {
            value.reset();
            return;
        }
        T contained{};
        (*this)(contained);
        value = contained;
    }
    template <size_t N>
    void operator()(std::bitset<N>& bits) {
        for (size_t word = 0; word < (N + 63) / 64; ++word) {
            u64 value = 0;
            (*this)(value);
            for (size_t bit = 0; bit < 64 && word * 64 + bit < N; ++bit) {
                bits[word * 64 + bit] = ((value >> bit) & 1) != 0;
            }
        }
    }
    void operator()(VaryingState& state) {
        (*this)(state.mask);
    }
    template <typename K, typename V>
    void operator()(std::map<K, V>& map) {
        u32 count{};
        (*this)(count);
        map.clear();
        for (u32 i = 0; i < count; ++i) {
            K key{};
            V value{};
            (*this)(key);
            (*this)(value);
            map.emplace(key, value);
        }
    }
    void operator()(std::vector<std::vector<u32>>& lists) {
        u32 count{};
        (*this)(count);
        if (count > in.size()) {
            throw std::out_of_range{"shader info"};
        }
        lists.assign(count, {});
        for (auto& list : lists) {
            u32 size{};
            (*this)(size);
            if (size > in.size() / sizeof(u32)) {
                throw std::out_of_range{"shader info"};
            }
            list.resize(size);
            for (u32& value : list) {
                (*this)(value);
            }
        }
    }
    template <typename Container>
        requires requires(Container& c) { c.begin()->operator<=>(*c.begin()); }
    void operator()(Container& descriptors) {
        u32 count{};
        (*this)(count);
        if (count > descriptors.max_size() || count > in.size()) {
            throw std::out_of_range{"shader info"};
        }
        descriptors.clear();
        for (u32 i = 0; i < count; ++i) {
            auto& descriptor = descriptors.emplace_back();
            VisitDescriptor(*this, descriptor);
        }
    }
    template <typename Descriptor>
    static void VisitDescriptor(Reader& io, Descriptor& descriptor);
};

template <typename Io, typename D>
void VisitConstantBuffer(Io& io, D& d) {
    io(d.index);
    io(d.count);
}
template <typename Io, typename E>
void VisitWriteExtent(Io& io, E& e) {
    io(e.bounded);
    io(e.guarded);
    io(e.const_end);
    io(e.local_stride);
    io(e.group_stride);
    io(e.guard_const);
    io(e.guard_local_stride);
    io(e.guard_group_stride);
}
template <typename Io, typename D>
void VisitStorageBuffer(Io& io, D& d) {
    io(d.cbuf_index);
    io(d.cbuf_offset);
    io(d.count);
    io(d.is_written);
    io(d.indirect_offset);
    VisitWriteExtent(io, d.write_extent);
    io(d.is_bindless_cbuf);
}
template <typename Io, typename D>
void VisitTextureBuffer(Io& io, D& d) {
    io(d.has_secondary);
    io(d.cbuf_index);
    io(d.cbuf_offset);
    io(d.shift_left);
    io(d.secondary_cbuf_index);
    io(d.secondary_cbuf_offset);
    io(d.secondary_shift_left);
    io(d.count);
    io(d.size_shift);
    io(d.handle_program);
}
template <typename Io, typename D>
void VisitImageBuffer(Io& io, D& d) {
    io(d.format);
    io(d.is_written);
    io(d.is_read);
    io(d.is_integer);
    io(d.cbuf_index);
    io(d.cbuf_offset);
    io(d.count);
    io(d.size_shift);
    io(d.handle_program);
}
template <typename Io, typename D>
void VisitTexture(Io& io, D& d) {
    io(d.type);
    io(d.is_depth);
    io(d.is_multisample);
    io(d.is_integer);
    io(d.has_secondary);
    io(d.cbuf_index);
    io(d.cbuf_offset);
    io(d.shift_left);
    io(d.secondary_cbuf_index);
    io(d.secondary_cbuf_offset);
    io(d.secondary_shift_left);
    io(d.count);
    io(d.size_shift);
    io(d.handle_program);
    io(d.is_descriptor_array);
    io(d.handle_is_pointer_word);
}
template <typename Io, typename D>
void VisitImage(Io& io, D& d) {
    io(d.type);
    io(d.format);
    io(d.is_written);
    io(d.is_read);
    io(d.is_integer);
    io(d.cbuf_index);
    io(d.cbuf_offset);
    io(d.count);
    io(d.size_shift);
    io(d.is_byte_addressed);
    io(d.handle_program);
    io(d.read_format);
    io(d.is_pixel_state);
}

template <typename Io, typename D>
void VisitAnyDescriptor(Io& io, D& d) {
    using T = std::remove_const_t<D>;
    if constexpr (std::is_same_v<T, ConstantBufferDescriptor>) {
        VisitConstantBuffer(io, d);
    } else if constexpr (std::is_same_v<T, StorageBufferDescriptor>) {
        VisitStorageBuffer(io, d);
    } else if constexpr (std::is_same_v<T, TextureBufferDescriptor>) {
        VisitTextureBuffer(io, d);
    } else if constexpr (std::is_same_v<T, ImageBufferDescriptor>) {
        VisitImageBuffer(io, d);
    } else if constexpr (std::is_same_v<T, TextureDescriptor>) {
        VisitTexture(io, d);
    } else {
        static_assert(std::is_same_v<T, ImageDescriptor>);
        VisitImage(io, d);
    }
}

template <typename Descriptor>
void Writer::VisitDescriptor(Writer& io, const Descriptor& descriptor) {
    VisitAnyDescriptor(io, descriptor);
}
template <typename Descriptor>
void Reader::VisitDescriptor(Reader& io, Descriptor& descriptor) {
    VisitAnyDescriptor(io, descriptor);
}

template <typename Io, typename I>
void VisitInfo(Io& io, I& info) {
    io(info.is_task);
    io(info.is_mesh);
    io(info.uses_workgroup_id);
    io(info.uses_local_invocation_id);
    io(info.uses_invocation_id);
    io(info.uses_invocation_info);
    io(info.uses_sample_id);
    io(info.uses_is_helper_invocation);
    io(info.uses_subgroup_invocation_id);
    io(info.uses_subgroup_shuffles);
    io(info.uses_quad_shuffles);
    io(info.uses_patches);
    io(info.interpolation);
    io(info.loads);
    io(info.stores);
    io(info.indexed_stores);
    io(info.passthrough);
    io(info.legacy_stores_mapping);
    io(info.loads_indexed_attributes);
    io(info.stores_frag_color);
    io(info.frag_color_components);
    io(info.stores_sample_mask);
    io(info.stores_frag_depth);
    io(info.loads_tess_level_outer);
    io(info.loads_tess_level_inner);
    io(info.stores_tess_level_outer);
    io(info.stores_tess_level_inner);
    io(info.stores_indexed_attributes);
    io(info.position_on_far_plane);
    io(info.stores_global_memory);
    io(info.uses_local_memory);
    io(info.uses_fp16);
    io(info.uses_fp64);
    io(info.uses_fp16_denorms_flush);
    io(info.uses_fp16_denorms_preserve);
    io(info.uses_fp32_denorms_flush);
    io(info.uses_fp32_denorms_preserve);
    io(info.uses_int8);
    io(info.uses_int16);
    io(info.uses_int64);
    io(info.uses_image_1d);
    io(info.uses_sampled_1d);
    io(info.uses_sparse_residency);
    io(info.uses_demote_to_helper_invocation);
    io(info.uses_subgroup_vote);
    io(info.demoted_conditional_barrier);
    io(info.uses_barrier_vote);
    io(info.uses_subgroup_mask);
    io(info.uses_fswzadd);
    io(info.uses_derivatives);
    io(info.uses_typeless_image_reads);
    io(info.uses_typeless_image_writes);
    io(info.uses_image_buffers);
    io(info.uses_shared_increment);
    io(info.uses_shared_decrement);
    io(info.uses_global_increment);
    io(info.uses_global_decrement);
    io(info.uses_atomic_f32_add);
    io(info.uses_atomic_f16x2_add);
    io(info.uses_atomic_f16x2_min);
    io(info.uses_atomic_f16x2_max);
    io(info.uses_atomic_f32x2_add);
    io(info.uses_atomic_f32x2_min);
    io(info.uses_atomic_f32x2_max);
    io(info.uses_atomic_s32_min);
    io(info.uses_atomic_s32_max);
    io(info.uses_int64_bit_atomics);
    io(info.uses_global_memory);
    io(info.requires_coherent_global_memory);
    io(info.requires_coherent_image_memory);
    io(info.binds_unmapped_pointer_word);
    io(info.uses_cooperative_matrix);
    io(info.orders_warp_shared_memory);
    io(info.native_global_bounds);
    io(info.storage_buffer_array);
    io(info.uses_atomic_image_u32);
    io(info.uses_shadow_lod);
    io(info.uses_rescaling_uniform);
    io(info.uses_cbuf_indirect);
    io(info.uses_render_area);
    io(info.used_constant_buffer_types);
    io(info.used_storage_buffer_types);
    io(info.used_indirect_cbuf_types);
    io(info.constant_buffer_mask);
    io(info.constant_buffer_used_sizes);
    io(info.nvn_buffer_base);
    io(info.nvn_buffer_used);
    io(info.requires_layer_emulation);
    io(info.emulated_layer);
    io(info.used_clip_distances);
    io(info.constant_buffer_descriptors);
    io(info.storage_buffers_descriptors);
    io(info.texture_buffer_descriptors);
    io(info.image_buffer_descriptors);
    io(info.texture_descriptors);
    io(info.handle_programs);
    io(info.image_descriptors);
    io(info.rect_textures);
}

} // Anonymous namespace

void SerializeInfo(const Info& info, std::vector<u8>& out) {
    Writer writer{out};
    VisitInfo(writer, info);
}

namespace {
/// Counts the fields a Visit function lists, without reading or writing them.
struct FieldCounter {
    size_t count = 0;
    template <typename T>
    void operator()(const T&) {
        ++count;
    }
};

template <typename T, typename Visit>
size_t CountVisited(Visit&& visit) {
    T value{};
    FieldCounter counter;
    visit(counter, value);
    return counter.count;
}
} // Anonymous namespace

VisitedInfoFields CountVisitedInfoFields() {
    VisitedInfoFields fields;
    fields.info = CountVisited<Info>([](FieldCounter& io, auto& v) { VisitInfo(io, v); });
    fields.constant_buffer = CountVisited<ConstantBufferDescriptor>(
        [](FieldCounter& io, auto& v) { VisitConstantBuffer(io, v); });
    fields.write_extent = CountVisited<StorageWriteExtent>(
        [](FieldCounter& io, auto& v) { VisitWriteExtent(io, v); });
    // The write extent counts as one field of its descriptor, as AggregateFieldCount counts it.
    fields.storage_buffer = CountVisited<StorageBufferDescriptor>(
                                [](FieldCounter& io, auto& v) { VisitStorageBuffer(io, v); }) -
                            fields.write_extent + 1;
    fields.texture_buffer = CountVisited<TextureBufferDescriptor>(
        [](FieldCounter& io, auto& v) { VisitTextureBuffer(io, v); });
    fields.image_buffer = CountVisited<ImageBufferDescriptor>(
        [](FieldCounter& io, auto& v) { VisitImageBuffer(io, v); });
    fields.texture =
        CountVisited<TextureDescriptor>([](FieldCounter& io, auto& v) { VisitTexture(io, v); });
    fields.image =
        CountVisited<ImageDescriptor>([](FieldCounter& io, auto& v) { VisitImage(io, v); });
    return fields;
}

bool DeserializeInfo(std::span<const u8>& in, Info& info) {
    try {
        Reader reader{in};
        VisitInfo(reader, info);
        return true;
    } catch (const std::out_of_range&) {
        return false;
    }
}

} // namespace Shader
