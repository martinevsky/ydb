UNITTEST_FOR(ydb/core/security/iam_delegation)

SIZE(MEDIUM)

SRCDIR(ydb/core/security/iam_delegation/ut)
SRCS(iam_delegation_actor_ut.cpp)

PEERDIR(
    library/cpp/testing/unittest
    ydb/library/actors/testlib
)

YQL_LAST_ABI_VERSION()

END()
