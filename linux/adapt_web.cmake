# Volundex - the web UI for Linux: '/' paths, no MFT engine, Linux folders.
#
# web/ is shared with Windows and embedded in volundex.exe, so it is not edited
# for Linux. This script writes an adapted copy for the Linux build. Every
# passage must occur exactly as often as stated; if web/ changes, the build
# stops here instead of shipping a UI that mixes the two path styles.
#
#   cmake -DSRC=<web> -DDST=<dir> -P adapt_web.cmake
function(swap var count from to)
    string(REPLACE "${from}" "" rest "${${var}}")
    string(LENGTH "${${var}}" a)
    string(LENGTH "${rest}" b)
    string(LENGTH "${from}" n)
    math(EXPR found "(${a} - ${b}) / ${n}")
    if(NOT found EQUAL count)
        message(FATAL_ERROR "adapt_web: expected ${count}, found ${found}: ${from}")
    endif()
    string(REPLACE "${from}" "${to}" out "${${var}}")
    set(${var} "${out}" PARENT_SCOPE)
endfunction()

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/page_script.cmake")
file(GLOB files "${SRC}/*.*")
file(MAKE_DIRECTORY "${DST}")
file(COPY ${files} DESTINATION "${DST}")

page_script("${SRC}" js)
swap(js 1 [=[return last === '\\' || last === '/' ? base + name : base + '\\' + name;]=] [=[return last === '/' ? base + name : base + '/' + name;]=])
swap(js 1 [=[if (rest.charAt(0) === '\\' || rest.charAt(0) === '/') rest]=] [=[if (rest.charAt(0) === '/') rest]=])
swap(js 1 [=[.replace(/[\\/]+$/, '').replace(/\//g, '\\').toLowerCase()]=] [=[.replace(/[/]+$/, '')]=])
swap(js 2 [=[.replace(/[\\/]+$/, '').toLowerCase()]=] [=[.replace(/[/]+$/, '')]=])
swap(js 4 [=[.replace(/[\\/]+$/, '')]=] [=[.replace(/[/]+$/, '')]=])
swap(js 2 [=[Math.max(s.lastIndexOf('\\'), s.lastIndexOf('/'))]=] [=[s.lastIndexOf('/')]=])
swap(js 1 [=[parts.join('\\').replace(/\\\\+/g, '\\')]=] [=[parts.join('/').replace(/\/\/+/g, '/')]=])
swap(js 1 [=[prefix + '\\' + c.name]=] [=[prefix + '/' + c.name]=])
swap(js 2 [=[.node.is_dir ? '\\' : '')]=] [=[.node.is_dir ? '/' : '')]=])
swap(js 1 [=[.replace(/[\\/]$/, '')]=] [=[.replace(/[/]$/, '')]=])
swap(js 2 [=[leaf.lastIndexOf('\\')]=] [=[leaf.lastIndexOf('/')]=])
swap(js 1 [=[el('span', 'csep', '\\')]=] [=[el('span', 'csep', '/')]=])
swap(js 1 [=[/^[A-Za-z]:[\\/]/.test(]=] [=[/^\//.test(]=])
swap(js 1 [=[/^[A-Za-z]:\\Users\\[^\\]+$/]=] [=[/^\/home\/[^/]+$/]=])
swap(js 1 [=[found.split('\\').pop()]=] [=[found.split('/').pop()]=])
swap(js 1 [=[.split(/([\\/])/)]=] [=[.split(/(\/)/)]=])
swap(js 1 [=[if (parts[pi] === '\\' || parts[pi] === '/')]=] [=[if (parts[pi] === '/')]=])
swap(js 1 [=[pathInput.value.trim() === 'C:\\']=] [=[pathInput.value.trim() === '/']=])
swap(js 1 [=[    xlate('tip-mft', 'Run Volundex as administrator to read a whole drive in seconds, protected folders included.')
]=] "")
swap(js 1 [=[Elija una unidad o escriba una carpeta arriba.]=] [=[Elija un disco o escriba una carpeta arriba.]=])
swap(js 1 [=[{ en: 'Threads, excludes, reparse points and NTFS metafiles', nl: 'Threads, uitsluitingen, reparsepunten en NTFS-metabestanden', de: 'Threads, Ausschlüsse, Reparse-Punkte und NTFS-Metadateien', fr: 'Threads, exclusions, points de réanalyse et métadonnées NTFS', es: 'Hilos, exclusiones, puntos de reanálisis y metarchivos NTFS' }]=] [=[{ en: 'Threads, excludes and symbolic links', nl: 'Threads, uitsluitingen en symbolische links', de: 'Threads, Ausschlüsse und symbolische Links', fr: 'Threads, exclusions et liens symboliques', es: 'Hilos, exclusiones y enlaces simbólicos' }]=])
file(WRITE "${DST}/app.js" "${js}")

file(READ "${SRC}/styles.css" css)
swap(css 1 [=[.lbl::after { content: "\\";]=] [=[.lbl::after { content: "/";]=])
# There is no `volundex schedule` on Linux. The Refresh button in the same section
# also reloads the history, so only the schedule parts are hidden.
string(APPEND css "\n#hs-sched-h, #hs-sched-h + .hs-note, .hs-sched-table, #hs-sched-state { display: none; }\n")
file(WRITE "${DST}/styles.css" "${css}")

file(READ "${SRC}/index.html" html)
swap(html 1 [=[type="text" value="C:\"]=] [=[type="text" value="/"]=])
swap(html 1 [=[placeholder="C:\ or D:\Projects"]=] [=[placeholder="/ or /home"]=])
swap(html 1 [=[          <option value="mft">mft</option>
]=] "")
swap(html 1 [=[<label class="chk"><input type="checkbox" id="scan-meta">]=] [=[<label class="chk" hidden><input type="checkbox" id="scan-meta">]=])
swap(html 1 [=[title="Threads, excludes, reparse points and NTFS metafiles"]=] [=[title="Threads, excludes and symbolic links"]=])
swap(html 1 [=[id="hs-sched-h"]=] [=[id="hs-sched-h"]=])
swap(html 1 [=[id="hs-sched-state"]=] [=[id="hs-sched-state"]=])
swap(html 1 [=[C:\Windows\WinSxS]=] [=[/var/cache/*]=])
swap(html 1 [=[data-path="C:\" data-i18n-title="chip-c-title" title="One click — scan the system volume">C:\<]=] [=[data-path="/" data-i18n-title="chip-c-title" title="One click — scan the system volume">/<]=])
swap(html 1 [=[data-path="C:\Users" data-i18n-title="chip-users-title" title="One click — scan every user profile">C:\Users<]=] [=[data-path="/home" data-i18n-title="chip-users-title" title="One click — scan every user profile">/home<]=])
swap(html 1 [=[data-path="C:\Windows" data-i18n-title="chip-windows-title" title="One click — scan the Windows installation">C:\Windows<]=] [=[data-path="/usr" title="/usr">/usr<]=])
swap(html 1 [=[data-path="C:\ProgramData" data-i18n-title="chip-programdata-title" title="One click — scan installed program data">C:\ProgramData<]=] [=[data-path="/var" data-i18n-title="chip-programdata-title" title="One click — scan installed program data">/var<]=])
file(WRITE "${DST}/index.html" "${html}")
