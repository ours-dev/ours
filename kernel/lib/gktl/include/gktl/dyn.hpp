#ifndef GKTL_DYN_HPP
#define GKTL_DYN_HPP

#include <memory>
#include <meta>
#include <utility>
#include <vector>

namespace gktl {

template <typename T>
class Dyn {
  private:
    struct Vtable;

    consteval {
        std::vector<std::meta::data_member_spec> vtable_members;
        auto members = std::meta::members_of(^^T, std::meta::access_context::current());

        for (auto member: members) {
            if (std::meta::is_function(member) && !std::meta::is_constructor(member) &&
                !std::meta::is_destructor(member) && !std::meta::is_static(member)) {

                auto ret_type = std::meta::return_type_of(member);
                auto params = std::meta::parameters_of(member);
                std::vector<std::meta::info> erased_params;

                if (std::meta::is_const_qualified(member)) {
                    erased_params.push_back(std::meta::type_of(^^void const *));
                } else {
                    erased_params.push_back(std::meta::type_of(^^void *));
                }

                for (auto param: params) {
                    erased_params.push_back(std::meta::type_of(param));
                }

                auto fn_ptr_type = std::meta::make_pointer_type(
                    std::meta::make_function_type(ret_type, erased_params));
                vtable_members.push_back(
                    std::meta::data_member_spec(fn_ptr_type, std::meta::name_of(member)));
            }
        }
        vtable_members.push_back(std::meta::data_member_spec(
            std::meta::make_pointer_type(std::meta::make_function_type(^^void,
                                                                       {
                                                                           ^^void *})),
            "__destroy"));

        std::meta::define_aggregate(^^Vtable, vtable_members);
    }

    /// Exploratory sketch: build a Vtable for |U| with void*-erased thunks.
    template <typename U>
    consteval static auto make_vtable() -> Vtable * {
        static Vtable VTABLE;

        template inline for (auto member: std::meta::members_of(^^T)) {
            if (std::meta::is_function(member) && !std::meta::is_constructor(member) &&
                !std::meta::is_destructor(member) && !std::meta::is_static(member)) {

                VTABLE.[:member:] = [](void *self, auto &&...args) {
                    return (static_cast<U *>(self)->*[:member:])(
                        std::forward<decltype(args)>(args)...);
                };
            }
        }

        VTABLE.__destroy = [](void *self) { delete static_cast<U *>(self); };

        return &VTABLE;
    }

    Vtable const *m_vtable;
    void *m_instance;

  public:
    template <typename U>
    Dyn(U &obj) : m_instance(std::addressof(obj)), m_vtable(make_vtable<U>()) {}

    ~Dyn() {
        if (m_instance && m_vtable) {
            m_vtable->__destroy(m_instance);
        }
    }

    auto operator->() const -> Vtable const * {
        return m_vtable;
    }
};
} // namespace gktl

#endif // #ifndef GKTL_DYN_HPP