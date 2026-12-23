# Damaged files on purpose

A tool that looks at every file on a disk will meet broken ones, and sometimes one that somebody broke on purpose. So we do it first.

A fuzz test takes a good file, changes it a little, and gives it to Volundex. Then again, millions of times. It keeps each change that reaches a new
part of the code and builds on it. Two watchers, AddressSanitizer and UndefinedBehaviorSanitizer, stop the test at the first read or write outside
the memory it may use, even if nothing visible happens.

**A reader passes when it answers any input with a result or an error message.** A crash, a hang or too much memory is a failure.

## What is tested

| Name | What it reads | Where |
|---|---|---|
| `snapshot` | A saved scan | Every change |
| `zip`, `inflate` | A ZIP archive and the compressed data in it | Every change |
| `metadata` | Author, title and camera in documents, PDF, photos and music | Every change |
| `content` | The text in documents, PDF, RTF, HTML and mail | Every change |
| `xml` | An XML report that is loaded again | Every change |
| `config` | Settings, policies, profiles, schedules and folder lists | Every change |
| `query` | What a user types in the search box | Every change |
| `pattern` | A regular expression and the text it searches | Every change |
| `http` | A request to the local web API | Every change |
| `usn` | The change journal of Windows | Every change |
| `image` | A VHD or VHDX disk image, and the NTFS file table in it | Every release |

The reader for a real drive uses the same code as `image`.

## Run it

You need Clang: [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) on Windows, or `clang` and `libclang-rt-dev` on Linux.

```powershell
cmake -S . -B build-fuzz -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DVOLUNDEX_FUZZ=ON
cmake --build build-fuzz --target volundex fuzz_readers
python tools/fuzz.py --bin build-fuzz/fuzz_readers.exe --exe build-fuzz/volundex.exe --seconds 600
```

On Linux, use `-S linux`. It ends with `fuzz: 12 of 12 readers passed` (11 on Linux). If not, it keeps the input that did it and names the file.

## What it found

Before the first release, this test found three serious mistakes and four small ones. All are fixed. Each has its own check in `volundex selftest`, and the
input that found it is tried first in every new run ([`tests/fuzz/found`](../tests/fuzz/found)).

| | What was wrong | When it could happen |
|---|---|---|
| Serious | Data behind the end of the NTFS file table was copied into a buffer that was too small. Volundex crashed; an image made for the purpose might have done more. | You scanned a disk image or drive with spare room in that table |
| Serious | The change journal was read up to two bytes too far | A journal ended in a record of only four or five bytes |
| Serious | Some regular expressions kept Volundex busy for hours. It now has its own matcher, whose work grows with the length of the text and not faster | Someone searched with a pattern such as `(a+)+b` |
| Small | The age of a file came out wrong | A damaged saved scan held a date billions of years away |
| Small | A search for an absurd age was not refused | Someone typed `age:>111111111111111d` |
| Small | Sizes that add up to more than a computer can count started again at zero, so a report could show a share far above 100% | A damaged saved scan held impossible sizes |
| Small | A stream name was read from an odd address, which some processors do not allow | A damaged disk image |

Found one we missed? Please report it [in private](../SECURITY.md).
