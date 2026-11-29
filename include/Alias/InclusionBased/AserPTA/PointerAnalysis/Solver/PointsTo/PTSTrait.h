//
// Created by peiming on 10/22/19.
//
#pragma once

#include <cstddef>
#include <cstdint>

namespace aser {
using NodeID = uint64_t;

extern const NodeID NULL_PTR;
extern const NodeID UNI_PTR;
extern const NodeID NULL_OBJ;
extern const NodeID UNI_OBJ;
extern const NodeID NORMAL_NODE_START_ID;

template <typename Pts> struct PTSTrait {
  using TargetID = NodeID;

  // thing that need to be provided
  using PtsTy = typename Pts::UnknownTypeError;
  // iterator type
  using iterator = typename Pts::UnknownTypeError;

  static inline void clearAll() { return Pts::unKnownMethodError; }

  static inline void onNewNodeCreation(NodeID id) {
    return Pts::unKnownMethodError(id);
  }

  static inline const PtsTy &getPointsTo(NodeID id) {
    return Pts::unKnownMethodError(id);
  }

  static inline bool unionWith(NodeID src, NodeID dst) {
    return Pts::unKnownMethodError(src, dst);
  }

  static inline bool intersectWith(NodeID src, NodeID dst) {
    return Pts::unKnownMethodError(src, dst);
  }

  static inline bool intersectWithNoSpecialNode(NodeID src, NodeID dst) {
    return Pts::unKnownMethodError(src, dst);
  }

  static inline bool insert(NodeID src, TargetID idx) {
    return Pts::unKnownMethodError(src, idx);
  }

  static inline bool has(NodeID src, TargetID idx) {
    return Pts::unKnownMethodError(src, idx);
  }

  static inline bool contains(NodeID src, NodeID dst) {
    return Pts::unKnownMethodError(src, dst);
  }

  static inline bool isEmpty(NodeID id) { return Pts::unKnownMethodError(id); }

  static inline iterator begin(NodeID id) {
    return Pts::unKnownMethodError(id);
  }

  static inline iterator end(NodeID id) { return Pts::unKnownMethodError(id); }

  static inline void clear(NodeID id) { return Pts::unKnownMethodError(id); }

  static inline size_t count(NodeID id) { return Pts::unKnownMethodError(id); }
  // return the set of nodes that the id is pointed by.
  static inline const PtsTy &getPointedBy(NodeID id) {
    return Pts::unKnownMethodError(id);
  }

  static inline constexpr bool supportPointedBy() { return Pts::unknownBool; }
};

} // namespace aser

#define DEFINE_PTS_TRAIT(IMPL)                                                 \
  namespace aser {                                                             \
  template <> struct PTSTrait<IMPL> {                                          \
    using TargetID = NodeID;                                                   \
                                                                               \
    using PtsTy = typename IMPL::PtsTy;                                        \
    using iterator = typename IMPL::iterator;                                  \
                                                                               \
    static inline void clearAll() { return IMPL::clearAll(); }                 \
                                                                               \
    static inline void onNewNodeCreation(NodeID id) {                          \
      return IMPL::onNewNodeCreation(id);                                      \
    }                                                                          \
                                                                               \
    static inline const PtsTy &getPointsTo(NodeID id) {                        \
      return IMPL::getPointsTo(id);                                            \
    }                                                                          \
                                                                               \
    static inline bool unionWith(NodeID src, NodeID dst) {                     \
      return IMPL::unionWith(src, dst);                                        \
    }                                                                          \
                                                                               \
    static inline bool intersectWith(NodeID src, NodeID dst) {                 \
      return IMPL::intersectWith(src, dst);                                    \
    }                                                                          \
                                                                               \
    static inline bool intersectWithNoSpecialNode(NodeID src, NodeID dst) {    \
      return IMPL::intersectWithNoSpecialNode(src, dst);                       \
    }                                                                          \
                                                                               \
    static inline bool insert(NodeID src, TargetID idx) {                      \
      return IMPL::insert(src, idx);                                           \
    }                                                                          \
                                                                               \
    static inline bool has(NodeID src, TargetID idx) {                         \
      return IMPL::has(src, idx);                                              \
    }                                                                          \
                                                                               \
    static inline bool contains(NodeID src, NodeID dst) {                      \
      return IMPL::contains(src, dst);                                         \
    }                                                                          \
                                                                               \
    static inline bool isEmpty(NodeID id) { return IMPL::isEmpty(id); }        \
                                                                               \
    static inline iterator begin(NodeID id) { return IMPL::begin(id); }        \
                                                                               \
    static inline iterator end(NodeID id) { return IMPL::end(id); }            \
                                                                               \
    static inline void clear(NodeID id) { return IMPL::clear(id); }            \
                                                                               \
    static inline size_t count(NodeID id) { return IMPL::count(id); }          \
                                                                               \
    static inline constexpr bool supportPointedBy() {                          \
      return IMPL::supportPointedBy();                                         \
    }                                                                          \
                                                                               \
    static inline bool equal(NodeID src, NodeID dst) {                         \
      return IMPL::equal(src, dst);                                            \
    }                                                                          \
                                                                               \
    static inline const PtsTy &getPointedBy(NodeID id) {                       \
      if (IMPL::supportPointedBy())                                            \
        return IMPL::getPointedBy(id);                                         \
      else                                                                     \
        llvm_unreachable("not supported by BitVectorPTS, use PointedByPts "    \
                         "instead ");                                          \
    }                                                                          \
  };                                                                           \
  }
