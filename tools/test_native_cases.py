"""Regression coverage for standard-user and elevated Windows test output."""
import unittest

from check_docs_truth import documented_suite_size, native_cases


def enumerated(total):
    return [f"PASS vss/list-all  ({total} shadow copy(ies) on the system)"] + [
        f"PASS vss/list-id-parses-back  ({{aaaaaaaa-1111-2222-3333-{i:012x}}})"
        for i in range(min(total, 4))
    ]


class NativeCases(unittest.TestCase):
    def test_multiple_snapshots(self):
        for count in (0, 1, 4, 9):
            with self.subTest(count=count):
                names = native_cases("\r\n".join(enumerated(count)))
                self.assertEqual(len(names), 1 + min(count, 4))

    def test_repeated_input(self):
        rows = enumerated(2)
        rows[2] = rows[1].replace("aaaaaaaa", "AAAAAAAA")
        with self.assertRaisesRegex(RuntimeError, "duplicate"):
            native_cases("\n".join(rows))

    def test_repeated_name_with_different_detail(self):
        with self.assertRaisesRegex(RuntimeError, "duplicate"):
            native_cases("PASS sample/one (A)\nPASS sample/one (B)")

    def test_incomplete_or_malformed_enumeration(self):
        for rows in (enumerated(2)[:-1], enumerated(1)[1:], ["PASS vss/list-id-parses-back (bad)"],
                     ["PASS vss/list-all (bad)"], [], ["PASS "]):
            with self.subTest(rows=rows), self.assertRaises(RuntimeError):
                native_cases("\n".join(rows))

    def test_host_dependent_coverage(self):
        note = "NOTE process is elevated: the unelevated create-attempt case is skipped by design"
        for host in (enumerated(0), enumerated(1), enumerated(5), ["PASS vss/list-refusal-names-error"]):
            log = "\n".join([note, "PASS fixture/base", *host])
            names = native_cases(log)
            self.assertEqual(len(names), len(host) + 1)
            self.assertEqual(documented_suite_size(names, log), 5)

    def test_standard_user(self):
        self.assertEqual(documented_suite_size(["one", "two"], ""), 2)


if __name__ == "__main__":
    unittest.main()

