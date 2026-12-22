// Apply saved preferences before first paint. Only same-origin code runs.
(function () {
  try {
    var saved = document.querySelector('meta[name="volundex-ui"]').content;
    if (saved) {
      saved = JSON.parse(saved);
      for (var k in saved) if (k.indexOf('volundex.') === 0) localStorage.setItem(k, saved[k]);
    }
  } catch (e) {}
  try {
    var t = localStorage.getItem('volundex.theme') || 'auto';
    var d = localStorage.getItem('volundex.density') || 'comfortable';
    var c = localStorage.getItem('volundex.complexity') || 'normal';
    if (c !== 'simple' && c !== 'expert') c = 'normal';
    var l = localStorage.getItem('volundex.lang') ||
      String((navigator.languages && navigator.languages[0]) || navigator.language || 'en').toLowerCase().slice(0, 2);
    if (['en', 'nl', 'de', 'fr', 'es'].indexOf(l) < 0) l = 'en';
    document.documentElement.setAttribute('lang', l);
    document.documentElement.setAttribute('data-theme', t);
    document.documentElement.setAttribute('data-density', d);
    document.documentElement.setAttribute('data-complexity', c);
  } catch (e) {}
})();

// Volundex web UI — vanilla JS, no dependencies, no external requests.
// Everything is rendered from the same-origin API implemented in src/api.cpp.
// Two virtual lists (folder tree, detail table) keep the DOM bounded, so a
// 50k-row folder costs the same as a 50-row one.
(function () {
  'use strict';

  // ------------------------------------------------------------- constants
  // The stylesheet owns dynamic geometry too. Never interpolate a path,
  // query or user-supplied selector into a rule. Reuse slots after a redraw.
  var sheet = new CSSStyleSheet(), slots = new WeakMap(), freeSlots = [];
  document.adoptedStyleSheets = document.adoptedStyleSheets.concat(sheet);
  function layout(node) {
    var slot = slots.get(node);
    if (slot === undefined) {
      slot = freeSlots.length ? freeSlots.pop() : sheet.cssRules.length;
      if (slot === sheet.cssRules.length) {
        sheet.insertRule('[data-layout="' + slot + '"][data-layout][data-layout] {}', slot);
      }
      slots.set(node, slot);
      node.dataset.layout = String(slot);
    }
    return sheet.cssRules[slot].style;
  }
  function releaseLayout(node) {
    var slot = slots.get(node);
    if (slot === undefined) return;
    sheet.cssRules[slot].style.cssText = '';
    slots.delete(node);
    delete node.dataset.layout;
    freeSlots.push(slot);
  }
  new MutationObserver(function (records) {
    records.forEach(function (r) {
      r.removedNodes.forEach(function (n) {
        if (n.nodeType !== 1 || n.isConnected) return;
        releaseLayout(n);
        n.querySelectorAll('[data-layout]').forEach(releaseLayout);
      });
    });
  }).observe(document, { subtree: true, childList: true });

  var API = '/api/v1';
  var PAGE = 5000;          // /children limit is clamped to 5000 by the server
  var AUTO_PAGES = 3;       // load up to 15k direct children before asking
  var SEARCH_LIMIT = 2000;  // /search limit is clamped to 2000
  var FLAT_LIMIT = 40000;   // /tree max_nodes is clamped to 40000
  var FLAT_DEPTH = 12;      // /tree depth is clamped to 12
  var TM_NODES = 6000;      // treemap source nodes
  var TM_DEPTH = 4;
  // localStorage keys built from parts: a filter in the authoring pipeline
  // kept collapsing the dotted literals into '***'.
  var TM_MODE_KEY = 'volundex.tm' + 'Mode';
  var PIE_MAX_SLICES = 12;  // a pie with more slices than this degrades to a bar list

  var SEARCH_HIST_KEY = 'volundex.search' + 'History.v1';
  var SEARCH_PIN_KEY = 'volundex.search' + 'Pins.v1';
  var SEARCH_HIST_MAX = 20;

  // Display-option keys, split for the same reason the search keys are: a
  // dotted literal gets folded by the authoring pipeline.
  var HL_KEY = 'volundex.high' + 'light.v1';
  var COL_KEY = 'volundex.col' + 'vis.v1';
  var DELTA_KEY = 'volundex.size' + 'Delta.v1';
  var LONG_PATH_MAX = 260;      // the classic Windows MAX_PATH limit

  // Interface complexity. One persisted level decides how much UI exists:
  // Simple keeps the tree, the contents table and the chart; Normal is the
  // full analyser; Expert adds the engine/threads/priority block and the raw
  // flag word. index.html applies the stored value before first paint.
  var COMPLEXITY_KEY = 'volundex.complex' + 'ity';
  // The global "/" accelerator is a single-key shortcut (WCAG 2.1.4), so
  // it has a persisted off switch in the Help/About panel.
  var SHORTCUTS_KEY = 'volundex.short' + 'cuts';
  var COMPLEXITY_RANK = { simple: 0, normal: 1, expert: 2 };
  var COMPLEXITY_ORDER = ['simple', 'normal', 'expert'];
  var COMPLEXITY_NOTE = {
    simple: 'Simple — advanced panels and columns are hidden',
    normal: 'Normal — every column and analysis view',
    expert: 'Expert — engine, threads, priority and raw flags'
  };
  var COMPLEXITY_NOTE_KEY = { simple: 'cplx-note-simple', normal: 'cplx-note-normal', expert: 'cplx-note-expert' };

  // Expanding the tree by rule has to stay bounded in requests as well as in
  // DOM nodes: one expanded folder is one branch page.
  var EXPAND_MAX_FOLDERS = 200;
  var EXPAND_FETCH_CAP = 80;
  var EXPAND_MAX_LEVEL = 6;

  var NF_DIR = 1, NF_REPARSE = 2, NF_HIDDEN = 4, NF_SYSTEM = 8,
      NF_COMPRESSED = 16, NF_SPARSE = 32, NF_HARDLINK = 64, NF_META = 128;

  var EXPORT_FORMATS = ['csv', 'xlsx', 'pdf', 'xml', 'html', 'json'];

  // Column model. `width` 0 means the flexible name column. `need` names a
  // condition that has to hold before the column is worth a slot: owner only
  // exists once the API resolves owners, cost only once a price per GB is set.
  // `level` is the complexity level that first shows the column: 0 Simple,
  // 1 Normal, 2 Expert. Simple's four columns answer "what is big?"; the rest
  // is detail an expert asked for.
  var COLS = [
    { key: 'name',  label: 'Name',        cls: 'c-name',  width: 0,   min: 160, sort: true,  level: 0 },
    { key: 'size',  label: 'Size',        cls: 'c-size',  width: 92,  min: 64,  sort: true,  num: true, level: 0 },
    { key: 'pct',   label: '% of parent', cls: 'c-pct',   width: 96,  min: 74,  sort: true,  num: true, level: 0 },
    { key: 'alloc', label: 'Allocated',   cls: 'c-alloc', width: 96,  min: 82,  sort: true,  num: true, level: 1 },
    { key: 'cost',  label: 'Est. cost',   cls: 'c-cost',  width: 100, min: 76,  sort: true,  num: true, need: 'cost', level: 1 },
    { key: 'files', label: 'Files',       cls: 'c-files', width: 84,  min: 54,  sort: true,  num: true, level: 1 },
    { key: 'dirs',  label: 'Folders',     cls: 'c-dirs',  width: 76,  min: 54,  sort: true,  num: true, level: 1 },
    { key: 'mtime', label: 'Modified',    cls: 'c-mtime', width: 148, min: 144, sort: true,  level: 0 },
    { key: 'owner', label: 'Owner',       cls: 'c-owner', width: 136, min: 80,  sort: false, need: 'owner', level: 1 },
    { key: 'attrs', label: 'Attr',        cls: 'c-attrs', width: 84,  min: 52,  sort: false, level: 1 },
    { key: 'flags', label: 'Flags',       cls: 'c-flags', width: 74,  min: 58,  sort: false, num: true, level: 2 }
  ];
  // String ids for the column labels; the English label above stays the
  // fallback and the tooltip source.
  var COL_I18N = {
    name: 'th-name', size: 'th-size', pct: 'col-pct', alloc: 'insp-alloc', cost: 'col-cost',
    files: 'k-files', dirs: 'pane-folders', mtime: 'insp-modified', owner: 'own-th-owner',
    attrs: 'col-attrs', flags: 'col-flags'
  };

  /* i18n-table:start */
  // Interface strings: one row per string id, English as the source and
  // nl / de / fr / es translations. Chrome only: help corpus, tooltips and
  // server-generated messages stay English. Keys are stable; edit values only.
  var I18N = {
    'brand-tagline': { en: 'disk analyser', nl: 'schijfanalysator', de: 'Festplattenanalyse', fr: 'analyse de disque', es: 'analizador de disco' },
    'new-scan': { en: 'New scan', nl: 'Nieuwe scan', de: 'Neuer Scan', fr: 'Nouvelle analyse', es: 'Nuevo análisis' },
    'scan-path-label': { en: 'Folder or volume to scan', nl: 'Map of volume om te scannen', de: 'Zu scannender Ordner oder Datenträger', fr: 'Dossier ou volume à analyser', es: 'Carpeta o volumen para analizar' },
    'scan-path-title': { en: 'Folder or volume root to scan', nl: 'Hoofdmap of volumepad om te scannen', de: 'Zu scannendes Stammverzeichnis oder Volume', fr: 'Racine de dossier ou volume à analyser', es: 'Raíz de carpeta o volumen para analizar' },
    'scan-engine': { en: 'Scan engine', nl: 'Scanengine', de: 'Scan-Engine', fr: 'Moteur d’analyse', es: 'Motor de análisis' },
    'scan-engine-title': { en: 'auto picks MFT when elevated, otherwise the filesystem walker', nl: 'auto kiest MFT met verhoogde rechten, anders de bestandssysteem-walker', de: 'auto wählt MFT mit erhöhten Rechten, sonst den Dateisystem-Walker', fr: 'auto choisit MFT avec des droits élevés, sinon le parcours du système de fichiers', es: 'auto elige MFT con permisos elevados; si no, el recorrido del sistema de archivos' },
    'scan-btn': { en: 'Scan', nl: 'Scannen', de: 'Scannen', fr: 'Analyser', es: 'Analizar' },
    'scan-btn-title': { en: 'Start scanning the path above', nl: 'Start een scan van het pad hierboven', de: 'Scan des oben genannten Pfads starten', fr: 'Lancer l’analyse du chemin ci-dessus', es: 'Iniciar el análisis de la ruta anterior' },
    'stop-btn': { en: 'Stop', nl: 'Stoppen', de: 'Stoppen', fr: 'Arrêter', es: 'Detener' },
    'stop-btn-title': { en: 'Cancel the running scan', nl: 'De lopende scan annuleren', de: 'Laufenden Scan abbrechen', fr: 'Annuler l’analyse en cours', es: 'Cancelar el análisis en curso' },
    'options-btn': { en: 'Options', nl: 'Opties', de: 'Optionen', fr: 'Options', es: 'Opciones' },
    'options-btn-title': { en: 'Threads, excludes, reparse points and NTFS metafiles', nl: 'Threads, uitsluitingen, reparsepunten en NTFS-metabestanden', de: 'Threads, Ausschlüsse, Reparse-Punkte und NTFS-Metadateien', fr: 'Threads, exclusions, points de réanalyse et métadonnées NTFS', es: 'Hilos, exclusiones, puntos de reanálisis y metarchivos NTFS' },
    'scans-btn': { en: 'Scans', nl: 'Scans', de: 'Scans', fr: 'Analyses', es: 'Análisis' },
    'scans-btn-title': { en: 'Scans held in memory for this session', nl: 'Scans die deze sessie in het geheugen staan', de: 'Scans im Speicher dieser Sitzung', fr: 'Analyses conservées en mémoire pour cette session', es: 'Análisis en memoria durante esta sesión' },
    'live-telemetry': { en: 'Scan telemetry', nl: 'Scantelemetrie', de: 'Scan-Telemetrie', fr: 'Télémétrie de l’analyse', es: 'Telemetría del análisis' },
    'conn-connecting': { en: 'connecting', nl: 'verbinden', de: 'verbinde', fr: 'connexion', es: 'conectando' },
    'conn-connected': { en: 'connected', nl: 'verbonden', de: 'verbunden', fr: 'connecté', es: 'conectado' },
    'conn-offline': { en: 'offline', nl: 'offline', de: 'offline', fr: 'hors ligne', es: 'sin conexión' },
    'conn-loading': { en: 'loading', nl: 'laden', de: 'laden', fr: 'chargement', es: 'cargando' },
    'conn-error': { en: 'error', nl: 'fout', de: 'Fehler', fr: 'erreur', es: 'error' },
    'conn-gone': { en: 'gone', nl: 'verdwenen', de: 'weg', fr: 'absent', es: 'ausente' },
    'k-files': { en: 'Files', nl: 'Bestanden', de: 'Dateien', fr: 'Fichiers', es: 'Archivos' },
    'k-folders': { en: 'Folders', nl: 'Mappen', de: 'Ordner', fr: 'Dossiers', es: 'Carpetas' },
    'k-size': { en: 'Size', nl: 'Grootte', de: 'Größe', fr: 'Taille', es: 'Tamaño' },
    'k-rate': { en: 'Files/s', nl: 'Bestanden/s', de: 'Dateien/s', fr: 'Fichiers/s', es: 'Archivos/s' },
    'k-engine': { en: 'Engine', nl: 'Engine', de: 'Engine', fr: 'Moteur', es: 'Motor' },
    'k-elapsed': { en: 'Elapsed', nl: 'Verstreken', de: 'Vergangen', fr: 'Écoulé', es: 'Transcurrido' },
    'view-options': { en: 'View options', nl: 'Weergaveopties', de: 'Ansichtsoptionen', fr: 'Options d’affichage', es: 'Opciones de vista' },
    'set-theme': { en: 'Appearance', nl: 'Weergave', de: 'Darstellung', fr: 'Apparence', es: 'Apariencia' },
    'set-detail': { en: 'How much detail to show', nl: 'Hoeveel details je wilt zien', de: 'Wie viele Details angezeigt werden', fr: 'Niveau de détail affiché', es: 'Cuánto detalle mostrar' },
    'set-rows': { en: 'Row height', nl: 'Rijhoogte', de: 'Zeilenhöhe', fr: 'Hauteur des lignes', es: 'Altura de las filas' },
    'core-total': { en: 'in total', nl: 'in totaal', de: 'insgesamt', fr: 'au total', es: 'en total' },
    'core-age': { en: 'Last changed', nl: 'Laatst gewijzigd', de: 'Zuletzt geändert', fr: 'Dernière modification', es: 'Última modificación' },
    'token-note': { en: 'Use the link printed by volundex serve. Keep it private.', nl: 'Gebruik de link van volundex serve. Deel deze niet.', de: 'Verwenden Sie den Link von volundex serve. Geben Sie ihn nicht weiter.', fr: 'Utilisez le lien affiché par volundex serve. Gardez-le confidentiel.', es: 'Use el enlace que muestra volundex serve. No lo comparta.' },
    'diff-new': { en: 'New', nl: 'Nieuw', de: 'Neu', fr: 'Ajout', es: 'Nuevo' },
    'diff-gone': { en: 'Removed', nl: 'Verwijderd', de: 'Entfernt', fr: 'Suppression', es: 'Eliminado' },
    'diff-replaced': { en: 'Type changed', nl: 'Type gewijzigd', de: 'Typ geändert', fr: 'Type modifié', es: 'Tipo cambiado' },
    'diff-grew': { en: 'Grew', nl: 'Groter', de: 'Größer', fr: 'Augmentation', es: 'Aumento' },
    'diff-shrank': { en: 'Shrank', nl: 'Kleiner', de: 'Kleiner', fr: 'Diminution', es: 'Disminución' },
    'core-age-tip': { en: '{0}: {1} in {2} {2|file|files} ({3})', nl: '{0}: {1} in {2} {2|bestand|bestanden} ({3})', de: '{0}: {1} in {2} {2|Datei|Dateien} ({3})', fr: '{0} : {1} dans {2} {2|fichier|fichiers} ({3})', es: '{0}: {1} en {2} {2|archivo|archivos} ({3})' },
    'drives-aria': { en: 'Drives', nl: 'Schijven', de: 'Laufwerke', fr: 'Lecteurs', es: 'Unidades' },
    'drive-unnamed': { en: 'Local disk', nl: 'Lokale schijf', de: 'Lokaler Datenträger', fr: 'Disque local', es: 'Disco local' },
    'drive-free': { en: '{0} free of {1}', nl: '{0} vrij van {1}', de: '{0} frei von {1}', fr: '{0} libres sur {1}', es: '{0} libres de {1}' },
    'exp-csv': { en: 'Table, opens in Excel', nl: 'Tabel, opent in Excel', de: 'Tabelle, öffnet in Excel', fr: 'Tableau, s’ouvre dans Excel', es: 'Tabla, se abre en Excel' },
    'exp-xlsx': { en: 'Excel workbook', nl: 'Excel-werkmap', de: 'Excel-Arbeitsmappe', fr: 'Classeur Excel', es: 'Libro de Excel' },
    'exp-pdf': { en: 'Report to print', nl: 'Rapport om te printen', de: 'Bericht zum Drucken', fr: 'Rapport à imprimer', es: 'Informe para imprimir' },
    'exp-xml': { en: 'For other programs', nl: 'Voor andere programma’s', de: 'Für andere Programme', fr: 'Pour d’autres logiciels', es: 'Para otros programas' },
    'exp-html': { en: 'Web page', nl: 'Webpagina', de: 'Webseite', fr: 'Page web', es: 'Página web' },
    'exp-json': { en: 'For scripts', nl: 'Voor scripts', de: 'Für Skripte', fr: 'Pour les scripts', es: 'Para scripts' },
    'tm-rings': { en: 'Rings', nl: 'Ringen', de: 'Ringe', fr: 'Anneaux', es: 'Anillos' },
    'tm-rings-title': { en: 'Rings — this folder in the middle, every ring outwards is one level deeper', nl: 'Ringen — deze map in het midden, elke ring naar buiten is één niveau dieper', de: 'Ringe — dieser Ordner in der Mitte, jeder Ring nach außen ist eine Ebene tiefer', fr: 'Anneaux — ce dossier au centre, chaque anneau vers l’extérieur est un niveau plus bas', es: 'Anillos — esta carpeta en el centro, cada anillo hacia fuera es un nivel más' },
    'tm-kind-rings': { en: 'Ring chart', nl: 'Ringdiagram', de: 'Ringdiagramm', fr: 'Graphique en anneaux', es: 'Gráfico de anillos' },
    'tm-note-rings': { en: 'colour = the 8 largest · grey = the rest', nl: 'kleur = de 8 grootste · grijs = de rest', de: 'Farbe = die 8 größten · Grau = der Rest', fr: 'couleur = les 8 plus grands · gris = le reste', es: 'color = los 8 mayores · gris = el resto' },
    'filters': { en: 'Filters', nl: 'Filters', de: 'Filter', fr: 'Filtres', es: 'Filtros' },
    'filters-title': { en: 'Filter by age, type and size, highlight rows, choose columns', nl: 'Filteren op leeftijd, type en grootte, rijen markeren, kolommen kiezen', de: 'Nach Alter, Typ und Größe filtern, Zeilen hervorheben, Spalten wählen', fr: 'Filtrer par âge, type et taille, surligner des lignes, choisir les colonnes', es: 'Filtrar por antigüedad, tipo y tamaño, resaltar filas, elegir columnas' },
    'home-title': { en: 'Start page', nl: 'Startpagina', de: 'Startseite', fr: 'Page d’accueil', es: 'Página de inicio' },
    'more-btn': { en: 'Settings', nl: 'Instellingen', de: 'Einstellungen', fr: 'Paramètres', es: 'Ajustes' },
    'more-btn-title': { en: 'Theme, detail, language and layout', nl: 'Thema, detail, taal en indeling', de: 'Design, Details, Sprache und Layout', fr: 'Thème, détail, langue et disposition', es: 'Tema, detalle, idioma y diseño' },
    'complexity-aria': { en: 'Interface complexity', nl: 'Interfacecomplexiteit', de: 'Oberflächenkomplexität', fr: 'Complexité de l’interface', es: 'Complejidad de la interfaz' },
    'cplx-simple': { en: 'Simple', nl: 'Eenvoudig', de: 'Einfach', fr: 'Simple', es: 'Simple' },
    'cplx-normal': { en: 'Normal', nl: 'Normaal', de: 'Normal', fr: 'Normal', es: 'Normal' },
    'cplx-expert': { en: 'Expert', nl: 'Expert', de: 'Experte', fr: 'Expert', es: 'Experto' },
    'cplx-simple-title': { en: 'Simple — folders, sizes and the chart; advanced panels and columns hidden', nl: 'Eenvoudig — mappen, groottes en de grafiek; geavanceerde panelen en kolommen verborgen', de: 'Einfach — Ordner, Größen und Diagramm; erweiterte Bereiche und Spalten ausgeblendet', fr: 'Simple — dossiers, tailles et graphique ; panneaux et colonnes avancés masqués', es: 'Simple — carpetas, tamaños y gráfico; paneles y columnas avanzados ocultos' },
    'cplx-normal-title': { en: 'Normal — every table column and analysis view', nl: 'Normaal — elke tabelkolom en analyseweergave', de: 'Normal — jede Tabellenspalte und Analyseansicht', fr: 'Normal — toutes les colonnes du tableau et vues d’analyse', es: 'Normal — todas las columnas de la tabla y vistas de análisis' },
    'cplx-expert-title': { en: 'Expert — adds engine, threads, priority and raw flag values', nl: 'Expert — voegt engine, threads, prioriteit en ruwe vlagwaarden toe', de: 'Experte — ergänzt Engine, Threads, Priorität und rohe Flag-Werte', fr: 'Expert — ajoute moteur, threads, priorité et valeurs brutes des attributs', es: 'Experto — añade motor, hilos, prioridad y valores brutos de indicadores' },
    'cplx-note-simple': { en: 'Simple — advanced panels and columns are hidden', nl: 'Eenvoudig — geavanceerde panelen en kolommen zijn verborgen', de: 'Einfach — erweiterte Bereiche und Spalten sind ausgeblendet', fr: 'Simple — les panneaux et colonnes avancés sont masqués', es: 'Simple — los paneles y columnas avanzados están ocultos' },
    'cplx-note-normal': { en: 'Normal — every column and analysis view', nl: 'Normaal — elke kolom en analyseweergave', de: 'Normal — jede Spalte und Analyseansicht', fr: 'Normal — toutes les colonnes et vues d’analyse', es: 'Normal — todas las columnas y vistas de análisis' },
    'cplx-note-expert': { en: 'Expert — engine, threads, priority and raw flags', nl: 'Expert — engine, threads, prioriteit en ruwe vlaggen', de: 'Experte — Engine, Threads, Priorität und Roh-Flags', fr: 'Expert — moteur, threads, priorité et indicateurs bruts', es: 'Experto — motor, hilos, prioridad e indicadores brutos' },
    'density-comfortable': { en: 'Comfortable', nl: 'Comfortabel', de: 'Komfortabel', fr: 'Confortable', es: 'Cómoda' },
    'density-compact': { en: 'Compact', nl: 'Compact', de: 'Kompakt', fr: 'Compact', es: 'Compacta' },
    'density-aria': { en: 'Row density: {0}', nl: 'Rijhoogte: {0}', de: 'Zeilendichte: {0}', fr: 'Densité des lignes : {0}', es: 'Densidad de filas: {0}' },
    'theme-auto': { en: 'Auto', nl: 'Auto', de: 'Auto', fr: 'Auto', es: 'Auto' },
    'theme-dark': { en: 'Dark', nl: 'Donker', de: 'Dunkel', fr: 'Sombre', es: 'Oscuro' },
    'theme-light': { en: 'Light', nl: 'Licht', de: 'Hell', fr: 'Clair', es: 'Claro' },
    'theme-aria-auto': { en: 'Colour theme: Auto (follow system)', nl: 'Kleurenthema: Auto (volgt systeem)', de: 'Farbschema: Auto (folgt dem System)', fr: 'Thème de couleur : Auto (suit le système)', es: 'Tema de color: Auto (sigue el sistema)' },
    'theme-aria-dark': { en: 'Colour theme: Dark', nl: 'Kleurenthema: Donker', de: 'Farbschema: Dunkel', fr: 'Thème de couleur : Sombre', es: 'Tema de color: Oscuro' },
    'theme-aria-light': { en: 'Colour theme: Light', nl: 'Kleurenthema: Licht', de: 'Farbschema: Hell', fr: 'Thème de couleur : Clair', es: 'Tema de color: Claro' },
    'reset-view': { en: 'Reset view', nl: 'Weergave herstellen', de: 'Ansicht zurücksetzen', fr: 'Réinitialiser la vue', es: 'Restablecer vista' },
    'reset-view-aria': { en: 'Reset view layout to defaults', nl: 'Weergave-indeling terugzetten naar standaard', de: 'Ansichtslayout auf Standard zurücksetzen', fr: 'Rétablir la disposition par défaut', es: 'Restablecer la disposición de la vista' },
    'help-btn': { en: 'Help', nl: 'Help', de: 'Hilfe', fr: 'Aide', es: 'Ayuda' },
    'help-btn-title': { en: 'About Volundex — what it does, what it never does, and the keyboard shortcuts', nl: 'Over Volundex — wat het doet, wat het nooit doet en de sneltoetsen', de: 'Über Volundex — was es tut, was es nie tut und die Tastenkürzel', fr: 'À propos de Volundex — ce qu’il fait, ce qu’il ne fait jamais et les raccourcis clavier', es: 'Acerca de Volundex — qué hace, qué nunca hace y los atajos de teclado' },
    'language': { en: 'Language', nl: 'Taal', de: 'Sprache', fr: 'Langue', es: 'Idioma' },
    'language-title': { en: 'Interface language', nl: 'Interfacetaal', de: 'Oberflächensprache', fr: 'Langue de l’interface', es: 'Idioma de la interfaz' },
    'open-scans': { en: 'Open scans', nl: 'Open scans', de: 'Offene Scans', fr: 'Analyses ouvertes', es: 'Análisis abiertos' },
    'scan-options': { en: 'Scan options', nl: 'Scanopties', de: 'Scanoptionen', fr: 'Options d’analyse', es: 'Opciones de análisis' },
    'opt-threads': { en: 'Threads', nl: 'Threads', de: 'Threads', fr: 'Threads', es: 'Hilos' },
    'opt-threads-title': { en: '0 uses every available core', nl: '0 gebruikt elke beschikbare kern', de: '0 nutzt jeden verfügbaren Kern', fr: '0 utilise tous les cœurs disponibles', es: '0 usa todos los núcleos disponibles' },
    'opt-reparse': { en: 'Follow reparse points', nl: 'Reparsepunten volgen', de: 'Reparse-Punkte folgen', fr: 'Suivre les points de réanalyse', es: 'Seguir puntos de reanálisis' },
    'opt-metafiles': { en: 'Include NTFS metafiles', nl: 'NTFS-metabestanden meenemen', de: 'NTFS-Metadateien einbeziehen', fr: 'Inclure les métadonnées NTFS', es: 'Incluir metarchivos NTFS' },
    'opt-excludes': { en: 'Excludes — one glob per line', nl: 'Uitsluitingen — één glob per regel', de: 'Ausschlüsse — ein Glob-Muster pro Zeile', fr: 'Exclusions — un motif glob par ligne', es: 'Exclusiones — un patrón glob por línea' },
    'retry': { en: 'Retry', nl: 'Opnieuw', de: 'Erneut versuchen', fr: 'Réessayer', es: 'Reintentar' },
    'dismiss': { en: 'Dismiss', nl: 'Sluiten', de: 'Schließen', fr: 'Fermer', es: 'Descartar' },
    'pane-folders': { en: 'Folders', nl: 'Mappen', de: 'Ordner', fr: 'Dossiers', es: 'Carpetas' },
    'pane-contents': { en: 'Contents', nl: 'Inhoud', de: 'Inhalt', fr: 'Contenu', es: 'Contenido' },
    'pane-treemap': { en: 'Treemap', nl: 'Treemap', de: 'Treemap', fr: 'Treemap', es: 'Treemap' },
    'btn-details': { en: 'Details', nl: 'Details', de: 'Details', fr: 'Détails', es: 'Detalles' },
    'btn-details-title': { en: 'Show the details of the selected item instead of the map', nl: 'De details van het geselecteerde item tonen in plaats van de kaart', de: 'Details des ausgewählten Elements statt der Karte anzeigen', fr: 'Afficher les détails de l’élément sélectionné à la place de la carte', es: 'Mostrar los detalles del elemento seleccionado en lugar del mapa' },
    'btn-map-back-title': { en: 'Back to the map', nl: 'Terug naar de kaart', de: 'Zurück zur Karte', fr: 'Revenir à la carte', es: 'Volver al mapa' },
    'insp-newest': { en: 'Newest file', nl: 'Nieuwste bestand', de: 'Neueste Datei', fr: 'Fichier le plus récent', es: 'Archivo más reciente' },
    'tip-newest': { en: 'Date of the most recently changed file in this folder and everything below it', nl: 'Datum van het laatst gewijzigde bestand in deze map en alles eronder', de: 'Datum der zuletzt geänderten Datei in diesem Ordner und allem darunter', fr: 'Date du fichier modifié le plus récemment dans ce dossier et ses sous-dossiers', es: 'Fecha del archivo modificado más recientemente en esta carpeta y todo lo que contiene' },
    'ct-cols-hidden': { en: '{0} {0|column does|columns do} not fit', nl: '{0} {0|kolom past|kolommen passen} niet', de: '{0} {0|Spalte passt|Spalten passen} nicht', fr: '{0} {0|colonne masquée|colonnes masquées} faute de place', es: '{0} {0|columna no cabe|columnas no caben}' },
    'ct-cols-hidden-title': { en: 'No room for: {0}. Make this pane wider or hide the map to see more columns.', nl: 'Geen plaats voor: {0}. Maak dit venster breder of verberg de kaart om meer kolommen te zien.', de: 'Kein Platz für: {0}. Verbreitern Sie diesen Bereich oder blenden Sie die Karte aus, um mehr Spalten zu sehen.', fr: 'Pas de place pour : {0}. Élargissez ce volet ou masquez la carte pour voir plus de colonnes.', es: 'Sin espacio para: {0}. Amplíe este panel u oculte el mapa para ver más columnas.' },
    'pane-inspector': { en: 'Inspector', nl: 'Inspector', de: 'Inspektor', fr: 'Inspecteur', es: 'Inspector' },
    'pane-map': { en: 'Map', nl: 'Kaart', de: 'Karte', fr: 'Carte', es: 'Mapa' },
    'pane-folders-aria': { en: 'Folders: show or hide the folder tree', nl: 'Mappen: de mappenboom tonen of verbergen', de: 'Ordner: Ordnerbaum ein- oder ausblenden', fr: 'Dossiers : afficher ou masquer l’arborescence', es: 'Carpetas: mostrar u ocultar el árbol de carpetas' },
    'pane-folders-title': { en: 'Show or hide the folder pane', nl: 'Mappenpaneel tonen of verbergen', de: 'Ordnerbereich ein- oder ausblenden', fr: 'Afficher ou masquer le volet des dossiers', es: 'Mostrar u ocultar el panel de carpetas' },
    'pane-map-aria': { en: 'Map: show or hide the treemap and inspector', nl: 'Kaart: de treemap en inspector tonen of verbergen', de: 'Karte: Treemap und Inspektor ein- oder ausblenden', fr: 'Carte : afficher ou masquer le treemap et l’inspecteur', es: 'Mapa: mostrar u ocultar el treemap y el inspector' },
    'pane-map-title': { en: 'Show or hide the treemap and inspector', nl: 'Treemap en inspector tonen of verbergen', de: 'Treemap und Inspektor ein- oder ausblenden', fr: 'Afficher ou masquer le treemap et l’inspecteur', es: 'Mostrar u ocultar el treemap y el inspector' },
    'tree-expand': { en: 'Expand…', nl: 'Uitvouwen…', de: 'Erweitern…', fr: 'Développer…', es: 'Expandir…' },
    'tree-expand-title': { en: 'Expand folders by level, or every folder above a size', nl: 'Mappen uitvouwen op niveau, of elke map boven een grootte', de: 'Ordner nach Ebene oder jeden Ordner über einer Größe erweitern', fr: 'Développer les dossiers par niveau, ou chaque dossier au-dessus d’une taille', es: 'Expandir carpetas por nivel, o todas las carpetas por encima de un tamaño' },
    'tree-collapse': { en: 'Collapse', nl: 'Samenvouwen', de: 'Einklappen', fr: 'Réduire', es: 'Contraer' },
    'tree-collapse-title': { en: 'Collapse every expanded folder except the current one', nl: 'Elke uitgevouwen map samenvouwen behalve de huidige', de: 'Alle erweiterten Ordner außer dem aktuellen einklappen', fr: 'Réduire tous les dossiers développés sauf le dossier actuel', es: 'Contraer todas las carpetas expandidas excepto la actual' },
    'expand-aria': { en: 'Expand folders', nl: 'Mappen uitvouwen', de: 'Ordner erweitern', fr: 'Développer les dossiers', es: 'Expandir carpetas' },
    'expand-levels': { en: 'Levels', nl: 'Niveaus', de: 'Ebenen', fr: 'Niveaux', es: 'Niveles' },
    'expand-levels-aria': { en: 'Number of levels to expand', nl: 'Aantal uit te vouwen niveaus', de: 'Anzahl der zu erweiternden Ebenen', fr: 'Nombre de niveaux à développer', es: 'Número de niveles a expandir' },
    'expand-levels-title': { en: 'Expand this many levels below the scan root', nl: 'Zoveel niveaus onder de scanroot uitvouwen', de: 'So viele Ebenen unter der Scan-Wurzel erweitern', fr: 'Développer autant de niveaux sous la racine de l’analyse', es: 'Expandir tantos niveles bajo la raíz del análisis' },
    'expand-folders-ge': { en: 'Folders ≥', nl: 'Mappen ≥', de: 'Ordner ≥', fr: 'Dossiers ≥', es: 'Carpetas ≥' },
    'expand-size-aria': { en: 'Expand every folder at least this large', nl: 'Elke map minstens deze grootte uitvouwen', de: 'Jeden Ordner ab dieser Größe erweitern', fr: 'Développer chaque dossier au moins de cette taille', es: 'Expandir toda carpeta de al menos este tamaño' },
    'expand-size-title': { en: 'Expand every folder at or above this size', nl: 'Elke map op of boven deze grootte uitvouwen', de: 'Jeden Ordner ab dieser Größe erweitern', fr: 'Développer chaque dossier à partir de cette taille', es: 'Expandir toda carpeta de este tamaño o mayor' },
    'expand-btn': { en: 'Expand', nl: 'Uitvouwen', de: 'Erweitern', fr: 'Développer', es: 'Expandir' },
    'expand-note': { en: 'Loads branches as needed; the DOM stays virtual.', nl: 'Laadt takken indien nodig; de DOM blijft virtueel.', de: 'Lädt Zweige bei Bedarf; das DOM bleibt virtuell.', fr: 'Charge les branches au besoin ; le DOM reste virtuel.', es: 'Carga las ramas según sea necesario; el DOM sigue siendo virtual.' },
    'th-name': { en: 'Name', nl: 'Naam', de: 'Name', fr: 'Nom', es: 'Nombre' },
    'th-size': { en: 'Size', nl: 'Grootte', de: 'Größe', fr: 'Taille', es: 'Tamaño' },
    'th-share': { en: 'Share', nl: 'Aandeel', de: 'Anteil', fr: 'Part', es: 'Cuota' },
    'tree-aria': { en: 'Folder tree', nl: 'Mappenboom', de: 'Ordnerbaum', fr: 'Arborescence des dossiers', es: 'Árbol de carpetas' },
    'empty-no-scan': { en: 'No scan yet', nl: 'Nog geen scan', de: 'Noch kein Scan', fr: 'Aucune analyse', es: 'Aún no hay análisis' },
    'empty-no-folders': { en: 'No folders', nl: 'Geen mappen', de: 'Keine Ordner', fr: 'Aucun dossier', es: 'Sin carpetas' },
    'foot-select-folder': { en: 'Select a folder to inspect it', nl: 'Selecteer een map om te inspecteren', de: 'Ordner auswählen, um ihn zu prüfen', fr: 'Sélectionnez un dossier pour l’inspecter', es: 'Seleccione una carpeta para inspeccionarla' },
    'foot-no-scan': { en: 'No scan loaded', nl: 'Geen scan geladen', de: 'Kein Scan geladen', fr: 'Aucune analyse chargée', es: 'No hay análisis cargado' },
    'foot-folders-shown': { en: '{0} {0|folder|folders} shown', nl: '{0} {0|map|mappen} getoond', de: '{0} Ordner angezeigt', fr: '{0} {0|dossier affiché|dossiers affichés}', es: '{0} {0|carpeta mostrada|carpetas mostradas}' },
    'foot-loaded': { en: '{0} of {1} loaded', nl: '{0} van {1} geladen', de: '{0} von {1} geladen', fr: '{0} sur {1} chargés', es: '{0} de {1} cargados' },
    'foot-all-loaded': { en: 'all loaded', nl: 'alles geladen', de: 'alle geladen', fr: 'tout est chargé', es: 'todo cargado' },
    'resize-folder-pane': { en: 'Resize folder pane', nl: 'Formaat van mappenpaneel aanpassen', de: 'Größe des Ordnerbereichs ändern', fr: 'Redimensionner le volet des dossiers', es: 'Cambiar tamaño del panel de carpetas' },
    'resize-analysis-pane': { en: 'Resize analysis pane', nl: 'Formaat van analysepaneel aanpassen', de: 'Größe des Analysebereichs ändern', fr: 'Redimensionner le volet d’analyse', es: 'Cambiar tamaño del panel de análisis' },
    'resize-inspector': { en: 'Resize inspector', nl: 'Formaat van inspector aanpassen', de: 'Größe des Inspektors ändern', fr: 'Redimensionner l’inspecteur', es: 'Cambiar tamaño del inspector' },
    'resize-dock': { en: 'Resize analysis dock', nl: 'Formaat van analyse-dock aanpassen', de: 'Größe des Analyse-Docks ändern', fr: 'Redimensionner le dock d’analyse', es: 'Cambiar tamaño del dock de análisis' },
    'current-folder': { en: 'Current folder', nl: 'Huidige map', de: 'Aktueller Ordner', fr: 'Dossier actuel', es: 'Carpeta actual' },
    'copy-btn': { en: 'Copy', nl: 'Kopiëren', de: 'Kopieren', fr: 'Copier', es: 'Copiar' },
    'copied-btn': { en: 'Copied', nl: 'Gekopieerd', de: 'Kopiert', fr: 'Copié', es: 'Copiado' },
    'copy-btn-title': { en: 'Copy this view as TSV (path, size, allocated, files, folders, modified) — Ctrl+C copies the selected row', nl: 'Deze weergave als TSV kopiëren (pad, grootte, toegewezen, bestanden, mappen, gewijzigd) — Ctrl+C kopieert de geselecteerde rij', de: 'Diese Ansicht als TSV kopieren (Pfad, Größe, belegt, Dateien, Ordner, geändert) — Strg+C kopiert die ausgewählte Zeile', fr: 'Copier cette vue en TSV (chemin, taille, alloué, fichiers, dossiers, modifié) — Ctrl+C copie la ligne sélectionnée', es: 'Copiar esta vista como TSV (ruta, tamaño, asignado, archivos, carpetas, modificado) — Ctrl+C copia la fila seleccionada' },
    'export': { en: 'Export', nl: 'Exporteren', de: 'Exportieren', fr: 'Exporter', es: 'Exportar' },
    'export-title': { en: 'Download the whole scan as {0}', nl: 'De hele scan downloaden als {0}', de: 'Den gesamten Scan als {0} herunterladen', fr: 'Télécharger toute l’analyse en {0}', es: 'Descargar todo el análisis como {0}' },
    'export-aria': { en: 'Export the whole scan as {0}', nl: 'De hele scan exporteren als {0}', de: 'Den gesamten Scan als {0} exportieren', fr: 'Exporter toute l’analyse en {0}', es: 'Exportar todo el análisis como {0}' },
    'export-first': { en: 'Scan something first', nl: 'Scan eerst iets', de: 'Zuerst einen Scan starten', fr: 'Lancez d’abord une analyse', es: 'Analice algo primero' },
    'export-aria-first': { en: 'Export as {0} — scan something first', nl: 'Exporteren als {0} — scan eerst iets', de: 'Als {0} exportieren — zuerst scannen', fr: 'Exporter en {0} — lancez d’abord une analyse', es: 'Exportar como {0} — analice algo primero' },
    'search-placeholder': { en: 'Find by name', nl: 'Zoek op naam', de: 'Nach Name suchen', fr: 'Rechercher par nom', es: 'Buscar por nombre' },
    'search-aria': { en: 'Find by name', nl: 'Zoek op naam', de: 'Nach Name suchen', fr: 'Rechercher par nom', es: 'Buscar por nombre' },
    'find-min-ph': { en: 'min size', nl: 'min. grootte', de: 'Mindestgröße', fr: 'taille min', es: 'tam. mínimo' },
    'find-min-aria': { en: 'Minimum size, for example 10M', nl: 'Minimumgrootte, bijvoorbeeld 10M', de: 'Mindestgröße, zum Beispiel 10M', fr: 'Taille minimale, par exemple 10M', es: 'Tamaño mínimo, por ejemplo 10M' },
    'find-age-aria': { en: 'Older than', nl: 'Ouder dan', de: 'Älter als', fr: 'Plus ancien que', es: 'Más antiguo que' },
    'opt-any-age': { en: 'any age', nl: 'elke leeftijd', de: 'jedes Alter', fr: 'tout âge', es: 'cualquier antigüedad' },
    'opt-30d': { en: '30 days', nl: '30 dagen', de: '30 Tage', fr: '30 jours', es: '30 días' },
    'opt-90d': { en: '90 days', nl: '90 dagen', de: '90 Tage', fr: '90 jours', es: '90 días' },
    'opt-1y': { en: '1 year', nl: '1 jaar', de: '1 Jahr', fr: '1 an', es: '1 año' },
    'opt-2y': { en: '2 years', nl: '2 jaar', de: '2 Jahre', fr: '2 ans', es: '2 años' },
    'find-kind-aria': { en: 'Entry kind', nl: 'Soort item', de: 'Eintragsart', fr: 'Type d’entrée', es: 'Tipo de entrada' },
    'opt-files-folders': { en: 'files+folders', nl: 'bestanden+mappen', de: 'Dateien+Ordner', fr: 'fichiers+dossiers', es: 'archivos+carpetas' },
    'opt-files': { en: 'files', nl: 'bestanden', de: 'Dateien', fr: 'fichiers', es: 'archivos' },
    'opt-folders': { en: 'folders', nl: 'mappen', de: 'Ordner', fr: 'dossiers', es: 'carpetas' },
    'find-content': { en: 'contents', nl: 'inhoud', de: 'Inhalt', fr: 'contenu', es: 'contenido' },
    'find-content-title': { en: 'Also search file contents through /grep (bounded read budget)', nl: 'Ook bestandsinhoud doorzoeken via /grep (begrensd leesbudget)', de: 'Auch Dateiinhalte über /grep durchsuchen (begrenztes Lesebudget)', fr: 'Rechercher aussi le contenu des fichiers via /grep (budget de lecture limité)', es: 'Buscar también el contenido de los archivos mediante /grep (presupuesto de lectura limitado)' },
    'table-scope-aria': { en: 'Table scope', nl: 'Tabelbereik', de: 'Tabellenbereich', fr: 'Portée du tableau', es: 'Alcance de la tabla' },
    'folder': { en: 'Folder', nl: 'Map', de: 'Ordner', fr: 'Dossier', es: 'Carpeta' },
    'view-descendants': { en: 'Descendants', nl: 'Onderliggende', de: 'Untergeordnete', fr: 'Descendants', es: 'Descendientes' },
    'view-descendants-title': { en: 'Largest descendants up to 12 levels deep, 64 per folder', nl: 'Grootste onderliggende items tot 12 niveaus diep, 64 per map', de: 'Größte Nachfahren bis 12 Ebenen tief, 64 pro Ordner', fr: 'Plus grands descendants jusqu’à 12 niveaux, 64 par dossier', es: 'Mayores descendientes hasta 12 niveles, 64 por carpeta' },
    'filters-cost-aria': { en: 'View filters and cost', nl: 'Weergavefilters en kosten', de: 'Ansichtsfilter und Kosten', fr: 'Filtres d’affichage et coût', es: 'Filtros de vista y coste' },
    'flt-type': { en: 'Type', nl: 'Type', de: 'Typ', fr: 'Type', es: 'Tipo' },
    'flt-group-aria': { en: 'Filter contents by file-type group', nl: 'Inhoud filteren op bestandstypegroep', de: 'Inhalt nach Dateitypgruppe filtern', fr: 'Filtrer le contenu par groupe de types de fichiers', es: 'Filtrar el contenido por grupo de tipo de archivo' },
    'flt-all-types': { en: 'all types', nl: 'alle typen', de: 'alle Typen', fr: 'tous les types', es: 'todos los tipos' },
    'flt-hideempty': { en: 'hide empty folders', nl: 'lege mappen verbergen', de: 'leere Ordner ausblenden', fr: 'masquer les dossiers vides', es: 'ocultar carpetas vacías' },
    'flt-hideempty-title': { en: 'Hide folders that contain no files at all', nl: 'Mappen verbergen die helemaal geen bestanden bevatten', de: 'Ordner ausblenden, die gar keine Dateien enthalten', fr: 'Masquer les dossiers qui ne contiennent aucun fichier', es: 'Ocultar las carpetas que no contienen ningún archivo' },
    'flt-minsize': { en: 'Min size', nl: 'Min. grootte', de: 'Mindestgröße', fr: 'Taille min.', es: 'Tamaño mín.' },
    'flt-minsize-title': { en: 'Hide rows smaller than this; accepts 10M, 1.5G, 900K', nl: 'Rijen kleiner dan dit verbergen; accepteert 10M, 1,5G, 900K', de: 'Zeilen unter dieser Größe ausblenden; akzeptiert 10M, 1.5G, 900K', fr: 'Masquer les lignes plus petites ; accepte 10M, 1.5G, 900K', es: 'Ocultar filas menores que esto; acepta 10M, 1.5G, 900K' },
    'flt-minsize-aria': { en: 'Hide rows under this size', nl: 'Rijen onder deze grootte verbergen', de: 'Zeilen unter dieser Größe ausblenden', fr: 'Masquer les lignes sous cette taille', es: 'Ocultar filas por debajo de este tamaño' },
    'flt-minsize-ph': { en: 'none', nl: 'geen', de: 'keine', fr: 'aucune', es: 'ninguno' },
    'flt-clear': { en: 'Clear filters', nl: 'Filters wissen', de: 'Filter zurücksetzen', fr: 'Effacer les filtres', es: 'Borrar filtros' },
    'display-options-aria': { en: 'Display options', nl: 'Weergaveopties', de: 'Anzeigeoptionen', fr: 'Options d’affichage', es: 'Opciones de visualización' },
    'highlight': { en: 'Highlight', nl: 'Markeren', de: 'Hervorheben', fr: 'Surligner', es: 'Resaltar' },
    'highlight-title': { en: 'Highlight rules and their legend', nl: 'Markeerregels en hun legenda', de: 'Hervorhebungsregeln und ihre Legende', fr: 'Règles de surlignage et leur légende', es: 'Reglas de resaltado y su leyenda' },
    'columns-btn': { en: 'Columns', nl: 'Kolommen', de: 'Spalten', fr: 'Colonnes', es: 'Columnas' },
    'columns-btn-title': { en: 'Show or hide table columns', nl: 'Tabelkolommen tonen of verbergen', de: 'Tabellenspalten ein- oder ausblenden', fr: 'Afficher ou masquer les colonnes du tableau', es: 'Mostrar u ocultar columnas de la tabla' },
    'delta-btn': { en: 'Δ Size', nl: 'Δ Grootte', de: 'Δ Größe', fr: 'Δ Taille', es: 'Δ Tamaño' },
    'delta-btn-title': { en: 'Show size changes since the previous scan of this folder instead of absolute sizes', nl: 'Groottewijzigingen sinds de vorige scan van deze map tonen in plaats van absolute groottes', de: 'Größenänderungen seit dem vorherigen Scan dieses Ordners statt absoluter Größen anzeigen', fr: 'Afficher les changements de taille depuis l’analyse précédente de ce dossier au lieu des tailles absolues', es: 'Mostrar cambios de tamaño desde el análisis anterior de esta carpeta en lugar de tamaños absolutos' },
    'price-gb': { en: 'Price / GB', nl: 'Prijs / GB', de: 'Preis / GB', fr: 'Prix / Go', es: 'Precio / GB' },
    'price-gb-title': { en: 'Cost is an estimate: price × allocated bytes ÷ 1,000,000,000 (1 GB = 10⁹ bytes)', nl: 'Kosten zijn een schatting: prijs × toegewezen bytes ÷ 1.000.000.000 (1 GB = 10⁹ bytes)', de: 'Kosten sind eine Schätzung: Preis × belegte Bytes ÷ 1.000.000.000 (1 GB = 10⁹ Bytes)', fr: 'Le coût est une estimation : prix × octets alloués ÷ 1 000 000 000 (1 Go = 10⁹ octets)', es: 'El coste es una estimación: precio × bytes asignados ÷ 1.000.000.000 (1 GB = 10⁹ bytes)' },
    'price-gb-aria': { en: 'Price per GB for the cost estimate', nl: 'Prijs per GB voor de kostenschatting', de: 'Preis pro GB für die Kostenschätzung', fr: 'Prix par Go pour l’estimation du coût', es: 'Precio por GB para la estimación de coste' },
    'cost-cur': { en: 'Cur', nl: 'Val', de: 'Währ', fr: 'Dev', es: 'Mon' },
    'cost-cur-title': { en: 'Currency symbol used in front of the estimate', nl: 'Valutasymbool vóór de schatting', de: 'Währungssymbol vor der Schätzung', fr: 'Symbole monétaire placé devant l’estimation', es: 'Símbolo de moneda delante de la estimación' },
    'cost-cur-aria': { en: 'Currency symbol', nl: 'Valutasymbool', de: 'Währungssymbol', fr: 'Symbole monétaire', es: 'Símbolo de moneda' },
    'hl-bold': { en: 'Bold ≥', nl: 'Vet ≥', de: 'Fett ≥', fr: 'Gras ≥', es: 'Negrita ≥' },
    'hl-big-title': { en: 'Bold rows at or above the size threshold', nl: 'Rijen vet op of boven de groottegrens', de: 'Zeilen fett ab der Größenschwelle', fr: 'Lignes en gras à partir du seuil de taille', es: 'Filas en negrita a partir del umbral de tamaño' },
    'hl-compress': { en: 'Compressed / sparse', nl: 'Gecomprimeerd / sparse', de: 'Komprimiert / Sparse', fr: 'Compressé / creux', es: 'Comprimido / disperso' },
    'hl-compress-title': { en: 'Compressed and sparse files — the API’s flag, or allocated smaller than logical', nl: 'Gecomprimeerde en sparse bestanden — de API-vlag, of toegewezen kleiner dan logisch', de: 'Komprimierte und Sparse-Dateien — das API-Flag oder belegt kleiner als logisch', fr: 'Fichiers compressés et creux — l’indicateur de l’API, ou alloué inférieur au logique', es: 'Archivos comprimidos y dispersos: el indicador de la API, o asignado menor que lógico' },
    'hl-long': { en: 'Path > 260 chars', nl: 'Pad > 260 tekens', de: 'Pfad > 260 Zeichen', fr: 'Chemin > 260 caractères', es: 'Ruta > 260 caracteres' },
    'hl-long-title': { en: 'Paths longer than 260 characters — the pre-long-path Windows limit', nl: 'Paden langer dan 260 tekens — de Windows-limiet vóór long paths', de: 'Pfade länger als 260 Zeichen — das Windows-Limit vor Long Paths', fr: 'Chemins de plus de 260 caractères — l’ancienne limite Windows', es: 'Rutas de más de 260 caracteres: el límite clásico de Windows' },
    'hl-threshold-sr': { en: 'Highlight size threshold', nl: 'Groottegrens voor markeren', de: 'Größenschwelle für Hervorhebung', fr: 'Seuil de taille du surlignage', es: 'Umbral de tamaño de resaltado' },
    'hl-note-on': { en: '{0} of 3 rules on · display only — no row is hidden', nl: '{0} van 3 regels aan · alleen weergave — er wordt geen rij verborgen', de: '{0} von 3 Regeln aktiv · nur Anzeige — keine Zeile wird ausgeblendet', fr: '{0} règle(s) sur 3 active(s) · affichage uniquement — aucune ligne n’est masquée', es: '{0} de 3 reglas activas · solo visualización: no se oculta ninguna fila' },
    'hl-note-off': { en: 'all rules off — nothing is painted', nl: 'alle regels uit — er wordt niets gemarkeerd', de: 'alle Regeln aus — nichts wird hervorgehoben', fr: 'toutes les règles sont désactivées — rien n’est surligné', es: 'todas las reglas desactivadas: no se resalta nada' },
    'col-all': { en: 'All columns', nl: 'Alle kolommen', de: 'Alle Spalten', fr: 'Toutes les colonnes', es: 'Todas las columnas' },
    'col-all-title': { en: 'Show every column again', nl: 'Alle kolommen opnieuw tonen', de: 'Alle Spalten wieder anzeigen', fr: 'Afficher à nouveau toutes les colonnes', es: 'Mostrar de nuevo todas las columnas' },
    'multi-strip': { en: 'Scan roots comparison', nl: 'Vergelijking van scanroots', de: 'Vergleich der Scan-Wurzeln', fr: 'Comparaison des racines d’analyse', es: 'Comparación de raíces de análisis' },
    'multi-root': { en: 'Root', nl: 'Root', de: 'Wurzel', fr: 'Racine', es: 'Raíz' },
    'multi-sort-head-aria': { en: 'Sort the root comparison', nl: 'De rootvergelijking sorteren', de: 'Wurzelvergleich sortieren', fr: 'Trier la comparaison des racines', es: 'Ordenar la comparación de raíces' },
    'multi-sort-name-title': { en: 'Sort by root name', nl: 'Sorteren op rootnaam', de: 'Nach Wurzelname sortieren', fr: 'Trier par nom de racine', es: 'Ordenar por nombre de raíz' },
    'multi-sort-size-title': { en: 'Sort by size', nl: 'Sorteren op grootte', de: 'Nach Größe sortieren', fr: 'Trier par taille', es: 'Ordenar por tamaño' },
    'multi-sort-files-title': { en: 'Sort by file count', nl: 'Sorteren op aantal bestanden', de: 'Nach Dateianzahl sortieren', fr: 'Trier par nombre de fichiers', es: 'Ordenar por número de archivos' },
    'multi-sort-pct-title': { en: 'Sort by share of the scan', nl: 'Sorteren op aandeel van de scan', de: 'Nach Anteil am Scan sortieren', fr: 'Trier par part de l’analyse', es: 'Ordenar por cuota del análisis' },
    'welcome-title': { en: 'See what fills your disk.', nl: 'Zie wat je schijf vult.', de: 'Sehen, was die Festplatte füllt.', fr: 'Voyez ce qui remplit votre disque.', es: 'Vea qué llena su disco.' },
    'welcome-body': { en: 'Choose a drive, or type a folder above. Volundex only reads: it never deletes, moves or sends anything.', nl: 'Kies een schijf of typ hierboven een map. Volundex leest alleen: het verwijdert, verplaatst of verstuurt nooit iets.', de: 'Wählen Sie ein Laufwerk oder geben Sie oben einen Ordner ein. Volundex liest nur: Es löscht, verschiebt und sendet nie etwas.', fr: 'Choisissez un lecteur ou saisissez un dossier ci-dessus. Volundex se contente de lire : il ne supprime, ne déplace et n’envoie jamais rien.', es: 'Elija una unidad o escriba una carpeta arriba. Volundex solo lee: nunca borra, mueve ni envía nada.' },
    'welcome-paths-aria': { en: 'Suggested targets — one click starts the scan', nl: 'Voorgestelde doelen — één klik start de scan', de: 'Vorgeschlagene Ziele — ein Klick startet den Scan', fr: 'Cibles suggérées — un clic lance l’analyse', es: 'Destinos sugeridos: un clic inicia el análisis' },
    'chip-c-title': { en: 'One click — scan the system volume', nl: 'Eén klik — de systeemvolume scannen', de: 'Ein Klick — das Systemvolume scannen', fr: 'Un clic — analyser le volume système', es: 'Un clic — analizar el volumen del sistema' },
    'chip-users-title': { en: 'One click — scan every user profile', nl: 'Eén klik — elk gebruikersprofiel scannen', de: 'Ein Klick — alle Benutzerprofile scannen', fr: 'Un clic — analyser tous les profils utilisateur', es: 'Un clic — analizar todos los perfiles de usuario' },
    'chip-windows-title': { en: 'One click — scan the Windows installation', nl: 'Eén klik — de Windows-installatie scannen', de: 'Ein Klick — die Windows-Installation scannen', fr: 'Un clic — analyser l’installation Windows', es: 'Un clic — analizar la instalación de Windows' },
    'chip-programdata-title': { en: 'One click — scan installed program data', nl: 'Eén klik — geïnstalleerde programmagegevens scannen', de: 'Ein Klick — installierte Programmdaten scannen', fr: 'Un clic — analyser les données des programmes installés', es: 'Un clic — analizar los datos de programas instalados' },
    'chip-home': { en: 'Home', nl: 'Startmap', de: 'Startordner', fr: 'Accueil', es: 'Inicio' },
    'chip-home-title': { en: 'One click — scan this user’s home folder', nl: 'Eén klik — de startmap van deze gebruiker scannen', de: 'Ein Klick — den Startordner dieses Benutzers scannen', fr: 'Un clic — analyser le dossier personnel de cet utilisateur', es: 'Un clic — analizar la carpeta personal de este usuario' },
    'chip-last': { en: 'Last scan', nl: 'Laatste scan', de: 'Letzter Scan', fr: 'Dernière analyse', es: 'Último análisis' },
    'chip-last-title': { en: 'One click — scan the folder you scanned last time', nl: 'Eén klik — de map scannen die u vorige keer scande', de: 'Ein Klick — den zuletzt gescannten Ordner scannen', fr: 'Un clic — analyser le dossier analysé la dernière fois', es: 'Un clic — analizar la carpeta analizada la última vez' },
    'reopen-last': { en: 'Reopen last scan', nl: 'Laatste scan heropenen', de: 'Letzten Scan wieder öffnen', fr: 'Rouvrir la dernière analyse', es: 'Reabrir el último análisis' },
    'retry-connection': { en: 'Retry connection', nl: 'Verbinding opnieuw proberen', de: 'Verbindung erneut versuchen', fr: 'Réessayer la connexion', es: 'Reintentar conexión' },
    'tip-treemap': { en: 'Double-click a treemap tile — or press Enter on it — to make that folder the treemap root.', nl: 'Dubbelklik op een treemaptegel — of druk erop op Enter — om die map de treemaproot te maken.', de: 'Doppelklicken Sie auf eine Treemap-Kachel — oder drücken Sie darauf die Eingabetaste —, um diesen Ordner zur Treemap-Wurzel zu machen.', fr: 'Double-cliquez sur une tuile du treemap — ou appuyez sur Entrée — pour faire de ce dossier la racine du treemap.', es: 'Haga doble clic en un mosaico del treemap — o pulse Intro — para convertir esa carpeta en la raíz del treemap.' },
    'tip-keys': { en: 'Arrow keys move; Enter opens; Space selects; Backspace goes up. Every pane works from the keyboard.', nl: 'Pijltjes verplaatsen; Enter opent; Spatie selecteert; Backspace gaat omhoog. Elk paneel werkt met het toetsenbord.', de: 'Pfeiltasten bewegen; Eingabe öffnet; Leertaste wählt aus; Rücktaste geht nach oben. Jeder Bereich ist per Tastatur bedienbar.', fr: 'Les flèches déplacent ; Entrée ouvre ; Espace sélectionne ; Retour arrière remonte. Chaque volet fonctionne au clavier.', es: 'Las flechas mueven; Intro abre; Espacio selecciona; Retroceso sube. Todos los paneles funcionan con el teclado.' },
    'tip-mft': { en: 'Run Volundex as administrator to read a whole drive in seconds, protected folders included.', nl: 'Start Volundex als administrator om een hele schijf in seconden te lezen, ook beveiligde mappen.', de: 'Starten Sie Volundex als Administrator, um ein ganzes Laufwerk in Sekunden zu lesen, auch geschützte Ordner.', fr: 'Lancez Volundex en tant qu’administrateur pour lire un disque entier en quelques secondes, dossiers protégés compris.', es: 'Ejecute Volundex como administrador para leer una unidad completa en segundos, incluidas las carpetas protegidas.' },
    'insp-copy-path': { en: 'Copy path', nl: 'Pad kopiëren', de: 'Pfad kopieren', fr: 'Copier le chemin', es: 'Copiar ruta' },
    'insp-copy-path-title': { en: 'Copy the full path of the selected item to the clipboard', nl: 'Het volledige pad van het geselecteerde item naar het klembord kopiëren', de: 'Vollständigen Pfad des ausgewählten Elements in die Zwischenablage kopieren', fr: 'Copier le chemin complet de l’élément sélectionné dans le presse-papiers', es: 'Copiar la ruta completa del elemento seleccionado al portapapeles' },
    'insp-no-selection': { en: 'No selection', nl: 'Geen selectie', de: 'Keine Auswahl', fr: 'Aucune sélection', es: 'Sin selección' },
    'insp-kind-root': { en: 'Scan root', nl: 'Scanroot', de: 'Scan-Wurzel', fr: 'Racine de l’analyse', es: 'Raíz del análisis' },
    'file': { en: 'File', nl: 'Bestand', de: 'Datei', fr: 'Fichier', es: 'Archivo' },
    'insp-alloc': { en: 'Allocated', nl: 'Toegewezen', de: 'Belegt', fr: 'Alloué', es: 'Asignado' },
    'insp-share': { en: 'Share of scan', nl: 'Aandeel van scan', de: 'Anteil am Scan', fr: 'Part de l’analyse', es: 'Cuota del análisis' },
    'insp-modified': { en: 'Modified', nl: 'Gewijzigd', de: 'Geändert', fr: 'Modifié', es: 'Modificado' },
    'insp-requested': { en: 'Requested', nl: 'Aangevraagd', de: 'Angefordert', fr: 'Demandé', es: 'Solicitado' },
    'insp-priority': { en: 'Priority', nl: 'Prioriteit', de: 'Priorität', fr: 'Priorité', es: 'Prioridad' },
    'insp-rawflags': { en: 'Raw flags', nl: 'Ruwe vlaggen', de: 'Roh-Flags', fr: 'Indicateurs bruts', es: 'Indicadores brutos' },
    'insp-show-contents': { en: 'Show contents', nl: 'Inhoud tonen', de: 'Inhalt anzeigen', fr: 'Afficher le contenu', es: 'Mostrar contenido' },
    'insp-parent': { en: 'Parent', nl: 'Bovenliggend', de: 'Übergeordnet', fr: 'Parent', es: 'Padre' },
    'insp-no-attrs': { en: 'no attributes', nl: 'geen attributen', de: 'keine Attribute', fr: 'aucun attribut', es: 'sin atributos' },
    'tm-blocks': { en: 'Blocks', nl: 'Blokken', de: 'Blöcke', fr: 'Blocs', es: 'Bloques' },
    'tm-iso': { en: 'Iso', nl: 'Iso', de: 'Iso', fr: 'Iso', es: 'Iso' },
    'tm-cushion': { en: 'Cushion', nl: 'Kussen', de: 'Kissen', fr: 'Coussin', es: 'Almohadilla' },
    'tm-pie': { en: 'Pie', nl: 'Taart', de: 'Kreis', fr: 'Camembert', es: 'Tarta' },
    'tm-blocks-title': { en: 'Flat squarified blocks', nl: 'Platte blokken volgens vierkanting', de: 'Flache, quadratisch optimierte Blöcke', fr: 'Blocs plats optimisés en carrés', es: 'Bloques planos cuadriculados' },
    'tm-iso-title': { en: 'Isometric blocks — block height follows size', nl: 'Isometrische blokken — blokhoogte volgt de grootte', de: 'Isometrische Blöcke — Blockhöhe folgt der Größe', fr: 'Blocs isométriques — la hauteur du bloc suit la taille', es: 'Bloques isométricos: la altura del bloque sigue el tamaño' },
    'tm-cushion-title': { en: 'Cushion blocks — each tile shaded as a pillow lit from the top-left; nested tiles get a shallower bevel', nl: 'Kussenblokken — elke tegel gearceerd als een kussen verlicht vanaf linksboven; geneste tegels krijgen een ondiepere rand', de: 'Kissenblöcke — jede Kachel wie ein von links oben beleuchtetes Kissen schattiert; verschachtelte Kacheln erhalten eine flachere Abschrägung', fr: 'Blocs coussin — chaque tuile est ombrée comme un coussin éclairé depuis le haut à gauche ; les tuiles imbriquées ont un biseau plus doux', es: 'Bloques almohadilla: cada mosaico se sombrea como una almohada iluminada desde arriba a la izquierda; los mosaicos anidados tienen un bisel más suave' },
    'tm-pie-title': { en: 'Pie of this folder; a bar list when there are more than 12 children', nl: 'Taart van deze map; een balkenlijst bij meer dan 12 kinderen', de: 'Kreisdiagramm dieses Ordners; eine Balkenliste bei mehr als 12 Kindern', fr: 'Camembert de ce dossier ; une liste à barres au-delà de 12 enfants', es: 'Tarta de esta carpeta; una lista de barras cuando hay más de 12 hijos' },
    'tm-up': { en: 'Up', nl: 'Omhoog', de: 'Hoch', fr: 'Monter', es: 'Subir' },
    'tm-up-title-parent': { en: 'Parent folder', nl: 'Bovenliggende map', de: 'Übergeordneter Ordner', fr: 'Dossier parent', es: 'Carpeta principal' },
    'tm-up-title-zoom': { en: 'Up one level in the treemap', nl: 'Eén niveau omhoog in de treemap', de: 'Eine Ebene nach oben in der Treemap', fr: 'Remonter d’un niveau dans le treemap', es: 'Subir un nivel en el treemap' },
    'tm-up-aria': { en: 'Treemap: up one level', nl: 'Treemap: één niveau omhoog', de: 'Treemap: eine Ebene nach oben', fr: 'Treemap : remonter d’un niveau', es: 'Treemap: subir un nivel' },
    'tm-path-aria': { en: 'Treemap path', nl: 'Treemap-pad', de: 'Treemap-Pfad', fr: 'Chemin du treemap', es: 'Ruta del treemap' },
    'tm-view-mode-aria': { en: 'Treemap view mode', nl: 'Treemap-weergavemodus', de: 'Treemap-Ansichtsmodus', fr: 'Mode d’affichage du treemap', es: 'Modo de vista del treemap' },
    'tm-canvas-aria': { en: 'Treemap of disk usage', nl: 'Treemap van schijfgebruik', de: 'Treemap der Datenträgernutzung', fr: 'Treemap de l’utilisation du disque', es: 'Treemap del uso del disco' },
    'tm-empty-wait': { en: 'The map appears as soon as folder sizes are known', nl: 'De kaart verschijnt zodra de mapgroottes bekend zijn', de: 'Die Karte erscheint, sobald die Ordnergrößen bekannt sind', fr: 'La carte apparaît dès que la taille des dossiers est connue', es: 'El mapa aparece en cuanto se conocen los tamaños de las carpetas' },
    'tm-empty-layout': { en: 'Laying out the treemap…', nl: 'Treemap indelen…', de: 'Treemap wird angeordnet…', fr: 'Disposition du treemap…', es: 'Distribuyendo el treemap…' },
    'tm-empty-unavailable': { en: 'Treemap unavailable for this folder', nl: 'Treemap niet beschikbaar voor deze map', de: 'Treemap für diesen Ordner nicht verfügbar', fr: 'Treemap indisponible pour ce dossier', es: 'Treemap no disponible para esta carpeta' },
    'tm-empty-nochildren': { en: 'This folder has no measurable children', nl: 'Deze map heeft geen meetbare onderliggende items', de: 'Dieser Ordner hat keine messbaren untergeordneten Einträge', fr: 'Ce dossier n’a aucun élément mesurable', es: 'Esta carpeta no tiene elementos medibles' },
    'tm-colour': { en: 'Colour', nl: 'Kleur', de: 'Farbe', fr: 'Couleur', es: 'Color' },
    'tm-legend-aria': { en: 'Treemap colour legend', nl: 'Kleurlegenda van de treemap', de: 'Farb-Legende der Treemap', fr: 'Légende des couleurs du treemap', es: 'Leyenda de color del treemap' },
    'tm-export-title': { en: 'Download this chart as a PNG at 2× — the filename follows the scanned folder', nl: 'Deze grafiek downloaden als PNG op 2× — de bestandsnaam volgt de gescande map', de: 'Dieses Diagramm als PNG in 2× herunterladen — der Dateiname folgt dem gescannten Ordner', fr: 'Télécharger ce graphique en PNG à 2× — le nom du fichier suit le dossier analysé', es: 'Descargar este gráfico como PNG a 2×: el nombre de archivo sigue a la carpeta analizada' },
    'tm-export-aria': { en: 'Export the treemap as a PNG image', nl: 'De treemap als PNG-afbeelding exporteren', de: 'Die Treemap als PNG-Bild exportieren', fr: 'Exporter le treemap en image PNG', es: 'Exportar el treemap como imagen PNG' },
    'tm-note-flat': { en: 'colour = the 8 largest · grey = the rest', nl: 'kleur = de 8 grootste · grijs = de rest', de: 'Farbe = die 8 größten · Grau = der Rest', fr: 'couleur = les 8 plus grands · gris = le reste', es: 'color = los 8 mayores · gris = el resto' },
    'tm-note-iso': { en: 'colour = the 8 largest · height = size · grey = the rest', nl: 'kleur = de 8 grootste · hoogte = grootte · grijs = de rest', de: 'Farbe = die 8 größten · Höhe = Größe · Grau = der Rest', fr: 'couleur = les 8 plus grands · hauteur = taille · gris = le reste', es: 'color = los 8 mayores · altura = tamaño · gris = el resto' },
    'tm-note-cushion': { en: 'colour = the 8 largest · lit from the top left · grey = the rest', nl: 'kleur = de 8 grootste · licht van linksboven · grijs = de rest', de: 'Farbe = die 8 größten · Licht von oben links · Grau = der Rest', fr: 'couleur = les 8 plus grands · éclairé en haut à gauche · gris = le reste', es: 'color = los 8 mayores · luz desde arriba a la izquierda · gris = el resto' },
    'tm-note-pie': { en: 'colour = the 8 largest · grey = the rest', nl: 'kleur = de 8 grootste · grijs = de rest', de: 'Farbe = die 8 größten · Grau = der Rest', fr: 'couleur = les 8 plus grands · gris = le reste', es: 'color = los 8 mayores · gris = el resto' },
    'tm-desc-empty': { en: 'No treemap yet. When a folder is shown, press Tab to reach the treemap, use the arrow keys to move between blocks, Enter to zoom into a folder, Space to select it and Escape to zoom out.', nl: 'Nog geen treemap. Zodra een map wordt getoond, bereikt u de treemap met Tab; gebruik de pijltjes om tussen blokken te bewegen, Enter om in een map te zoomen, Spatie om deze te selecteren en Escape om uit te zoomen.', de: 'Noch keine Treemap. Sobald ein Ordner angezeigt wird, erreichen Sie die Treemap mit Tab, bewegen sich mit den Pfeiltasten zwischen Blöcken, zoomen mit Eingabe in einen Ordner, wählen ihn mit der Leertaste aus und zoomen mit Escape heraus.', fr: 'Pas encore de treemap. Lorsqu’un dossier est affiché, appuyez sur Tab pour atteindre le treemap, utilisez les flèches pour vous déplacer entre les blocs, Entrée pour zoomer dans un dossier, Espace pour le sélectionner et Échap pour dézoomer.', es: 'Aún no hay treemap. Cuando se muestre una carpeta, pulse Tab para llegar al treemap, use las flechas para moverse entre bloques, Intro para ampliar una carpeta, Espacio para seleccionarla y Escape para alejarse.' },
    'tm-kind-pie': { en: 'Pie chart', nl: 'Taartdiagram', de: 'Kreisdiagramm', fr: 'Camembert', es: 'Gráfico de tarta' },
    'tm-kind-bar': { en: 'Bar list', nl: 'Balkenlijst', de: 'Balkenliste', fr: 'Liste à barres', es: 'Lista de barras' },
    'tm-kind-iso': { en: 'Isometric treemap', nl: 'Isometrische treemap', de: 'Isometrische Treemap', fr: 'Treemap isométrique', es: 'Treemap isométrico' },
    'tm-kind-cushion': { en: 'Cushioned treemap', nl: 'Kussentreemap', de: 'Kissen-Treemap', fr: 'Treemap coussin', es: 'Treemap almohadilla' },
    'tm-unit-slices': { en: '{0|slice|slices}', nl: '{0|schijf|schijven}', de: '{0|Segment|Segmente}', fr: '{0|secteur|secteurs}', es: '{0|porción|porciones}' },
    'tm-unit-rows': { en: '{0|row|rows}', nl: '{0|rij|rijen}', de: '{0|Zeile|Zeilen}', fr: '{0|ligne|lignes}', es: '{0|fila|filas}' },
    'tm-unit-blocks': { en: '{0|block|blocks}', nl: '{0|blok|blokken}', de: '{0|Block|Blöcke}', fr: '{0|bloc|blocs}', es: '{0|bloque|bloques}' },
    'tm-unit-tiles': { en: '{0|tile|tiles}', nl: '{0|tegel|tegels}', de: '{0|Kachel|Kacheln}', fr: '{0|tuile|tuiles}', es: '{0|mosaico|mosaicos}' },
    'tm-pick-selected': { en: 'selected', nl: 'geselecteerd', de: 'ausgewählt', fr: 'sélectionné', es: 'seleccionado' },
    'tm-pick-focused': { en: 'focused on', nl: 'focus op', de: 'fokussiert auf', fr: 'focus sur', es: 'enfocado en' },
    'tm-focus-line': { en: '{0}, {1}, {2} of this folder', nl: '{0}, {1}, {2} van deze map', de: '{0}, {1}, {2} dieses Ordners', fr: '{0}, {1}, {2} de ce dossier', es: '{0}, {1}, {2} de esta carpeta' },
    'tm-desc-main': { en: '{0} of {1}: {2} {3} totalling {4}', nl: '{0} van {1}: {2} {3} met totaal {4}', de: '{0} von {1}: {2} {3} mit insgesamt {4}', fr: '{0} de {1} : {2} {3} pour un total de {4}', es: '{0} de {1}: {2} {3} con un total de {4}' },
    'tm-aria-grouped': { en: ', with {0} {0|smaller item grouped|smaller items grouped}', nl: ', met {0} {0|kleiner item gegroepeerd|kleinere items gegroepeerd}', de: ', mit {0} {0|kleineren gruppierten Element|kleineren gruppierten Elementen}', fr: ', avec {0} {0|petit élément groupé|petits éléments groupés}', es: ', con {0} {0|elemento pequeño agrupado|elementos pequeños agrupados}' },
    'tm-desc-largest': { en: '. Largest is {0} at {1}', nl: '. Grootste is {0} met {1}', de: '. Größtes ist {0} mit {1}', fr: '. Le plus grand est {0} à {1}', es: '. El mayor es {0} con {1}' },
    'tm-desc-largest-none': { en: '. No block large enough to rank yet', nl: '. Nog geen blok groot genoeg om te tonen', de: '. Noch kein Block groß genug für eine Rangfolge', fr: '. Aucun élément dominant', es: '. Aún no hay un elemento mayor' },
    'tm-aria-hint': { en: '. Use Tab to reach the chart, arrow keys to move, Enter to zoom into a folder, Space to select it.', nl: '. Gebruik Tab om de grafiek te bereiken, pijltjes om te bewegen, Enter om in een map te zoomen en Spatie om deze te selecteren.', de: '. Mit Tab das Diagramm erreichen, Pfeiltasten zum Bewegen, Eingabe zum Hineinzoomen in einen Ordner, Leertaste zum Auswählen.', fr: '. Utilisez Tab pour atteindre le graphique, les flèches pour vous déplacer, Entrée pour zoomer dans un dossier, Espace pour le sélectionner.', es: '. Use Tab para llegar al gráfico, las flechas para moverse, Intro para ampliar una carpeta y Espacio para seleccionarla.' },
    'tm-aria-hint-out': { en: '. Use Tab to reach the chart, arrow keys to move, Enter to zoom into a folder, Space to select it and Escape to zoom out.', nl: '. Gebruik Tab om de grafiek te bereiken, pijltjes om te bewegen, Enter om in een map te zoomen, Spatie om deze te selecteren en Escape om uit te zoomen.', de: '. Mit Tab das Diagramm erreichen, Pfeiltasten zum Bewegen, Eingabe zum Hineinzoomen in einen Ordner, Leertaste zum Auswählen und Escape zum Herauszoomen.', fr: '. Utilisez Tab pour atteindre le graphique, les flèches pour vous déplacer, Entrée pour zoomer dans un dossier, Espace pour le sélectionner et Échap pour dézoomer.', es: '. Use Tab para llegar al gráfico, las flechas para moverse, Intro para ampliar una carpeta, Espacio para seleccionarla y Escape para alejarse.' },
    'tm-aria-focus': { en: '{0}, {1} {2}', nl: '{0}, {1} {2}', de: '{0}, {1} {2}', fr: '{0}, {1} {2}', es: '{0}, {1} {2}' },
    'tm-aria-main': { en: '{0} of {1}, {2} {3}, total {4}', nl: '{0} van {1}, {2} {3}, totaal {4}', de: '{0} von {1}, {2} {3}, gesamt {4}', fr: '{0} de {1}, {2} {3}, total {4}', es: '{0} de {1}, {2} {3}, total {4}' },
    'tm-grouped': { en: 'grouped', nl: 'gegroepeerd', de: 'gruppiert', fr: 'groupés', es: 'agrupados' },
    'analysis': { en: 'Analysis', nl: 'Analyse', de: 'Analyse', fr: 'Analyse', es: 'Análisis' },
    'tab-extensions': { en: 'Extensions', nl: 'Extensies', de: 'Erweiterungen', fr: 'Extensions', es: 'Extensiones' },
    'tab-groups': { en: 'Groups', nl: 'Groepen', de: 'Gruppen', fr: 'Groupes', es: 'Grupos' },
    'tab-owners': { en: 'Owners', nl: 'Eigenaren', de: 'Besitzer', fr: 'Propriétaires', es: 'Propietarios' },
    'tab-ages': { en: 'Ages', nl: 'Leeftijden', de: 'Alter', fr: 'Âges', es: 'Antigüedad' },
    'tab-top': { en: 'Top files', nl: 'Grootste bestanden', de: 'Größte Dateien', fr: 'Plus gros fichiers', es: 'Archivos mayores' },
    'tab-dupes': { en: 'Duplicates', nl: 'Duplicaten', de: 'Duplikate', fr: 'Doublons', es: 'Duplicados' },
    'tab-diff': { en: 'Diff', nl: 'Verschil', de: 'Diff', fr: 'Écarts', es: 'Diferencias' },
    'dock-hide': { en: 'Hide', nl: 'Verbergen', de: 'Ausblenden', fr: 'Masquer', es: 'Ocultar' },
    'dock-show': { en: 'Show', nl: 'Tonen', de: 'Einblenden', fr: 'Afficher', es: 'Mostrar' },
    'dock-hide-title': { en: 'Collapse the dock', nl: 'De dock samenvouwen', de: 'Das Dock einklappen', fr: 'Réduire le dock', es: 'Contraer el dock' },
    'dock-show-title': { en: 'Show the analysis dock', nl: 'De analysedock tonen', de: 'Das Analyse-Dock einblenden', fr: 'Afficher le dock d’analyse', es: 'Mostrar el dock de análisis' },
    'dock-views-aria': { en: 'Analysis views', nl: 'Analyseweergaven', de: 'Analyseansichten', fr: 'Vues d’analyse', es: 'Vistas de análisis' },
    'col-extension': { en: 'Extension', nl: 'Extensie', de: 'Erweiterung', fr: 'Extension', es: 'Extensión' },
    'dstate-ext': { en: 'Extensions appear after a scan finishes.', nl: 'Extensies verschijnen zodra een scan klaar is.', de: 'Erweiterungen erscheinen nach Abschluss eines Scans.', fr: 'Les extensions apparaissent une fois l’analyse terminée.', es: 'Las extensiones aparecen cuando termina un análisis.' },
    'dstate-grp': { en: 'Available when the scan finishes.', nl: 'Beschikbaar zodra de scan klaar is.', de: 'Verfügbar, sobald der Scan abgeschlossen ist.', fr: 'Disponible une fois l’analyse terminée.', es: 'Disponible cuando termina el análisis.' },
    'dstate-own': { en: 'Owner names arrive from the API when it can resolve them; a file with no owner of its own is counted against the folder that holds it.', nl: 'Eigenaarnamen komen van de API wanneer die ze kan herleiden; een bestand zonder eigen eigenaar wordt geteld bij de map die het bevat.', de: 'Besitzernamen liefert die API, wenn sie auflösbar sind; eine Datei ohne eigenen Besitzer wird dem enthaltenden Ordner zugerechnet.', fr: 'Les noms de propriétaire arrivent de l’API lorsqu’elle peut les résoudre ; un fichier sans propriétaire propre est compté pour le dossier qui le contient.', es: 'La API envía los nombres de propietario cuando puede resolverlos; un archivo sin propietario propio se cuenta en la carpeta que lo contiene.' },
    'dstate-age': { en: 'Age buckets appear after a scan finishes.', nl: 'Leeftijdsgroepen verschijnen zodra een scan klaar is.', de: 'Altersgruppen erscheinen nach Abschluss eines Scans.', fr: 'Les tranches d’âge apparaissent une fois l’analyse terminée.', es: 'Los rangos de antigüedad aparecen cuando termina un análisis.' },
    'dstate-top': { en: 'The largest files appear after a scan finishes.', nl: 'De grootste bestanden verschijnen zodra een scan klaar is.', de: 'Die größten Dateien erscheinen nach Abschluss eines Scans.', fr: 'Les plus gros fichiers apparaissent une fois l’analyse terminée.', es: 'Los archivos más grandes aparecen cuando termina un análisis.' },
    'dstate-dup': { en: 'Hashes same-size candidates on demand; nothing is read until you ask.', nl: 'Hasht kandidaten van gelijke grootte op verzoek; er wordt niets gelezen voordat u het vraagt.', de: 'Hasht Kandidaten gleicher Größe auf Anfrage; nichts wird gelesen, bevor Sie es anfordern.', fr: 'Hache les candidats de même taille à la demande ; rien n’est lu avant votre demande.', es: 'Calcula el hash de los candidatos del mismo tamaño bajo demanda; no se lee nada hasta que lo pida.' },
    'dstate-diff': { en: 'Snapshots record per-folder totals so two points in time can be compared.', nl: 'Snapshots leggen totalen per map vast zodat twee tijdstippen vergeleken kunnen worden.', de: 'Snapshots erfassen Summen pro Ordner, damit zwei Zeitpunkte vergleichbar sind.', fr: 'Les instantanés enregistrent les totaux par dossier pour comparer deux dates.', es: 'Las instantáneas registran totales por carpeta para comparar dos momentos.' },
    'grp-edit': { en: 'Edit groups', nl: 'Groepen bewerken', de: 'Gruppen bearbeiten', fr: 'Modifier les groupes', es: 'Editar grupos' },
    'grp-done': { en: 'Done editing', nl: 'Klaar met bewerken', de: 'Bearbeiten fertig', fr: 'Terminer la modification', es: 'Terminar edición' },
    'grp-edit-title': { en: 'Move extensions between the seven buckets', nl: 'Extensies tussen de zeven groepen verplaatsen', de: 'Erweiterungen zwischen den sieben Gruppen verschieben', fr: 'Déplacer les extensions entre les sept catégories', es: 'Mover extensiones entre los siete grupos' },
    'grp-hint': { en: 'Click a row to filter the contents table', nl: 'Klik op een rij om de inhoudstabel te filteren', de: 'Auf eine Zeile klicken, um die Inhaltstabelle zu filtern', fr: 'Cliquez sur une ligne pour filtrer le tableau de contenu', es: 'Haga clic en una fila para filtrar la tabla de contenido' },
    'grp-caption': { en: 'File-type groups. Each row is also a filter for the contents table.', nl: 'Bestandstypegroepen. Elke rij is ook een filter voor de inhoudstabel.', de: 'Dateitypgruppen. Jede Zeile ist zugleich ein Filter für die Inhaltstabelle.', fr: 'Groupes de types de fichiers. Chaque ligne filtre aussi le tableau de contenu.', es: 'Grupos de tipos de archivo. Cada fila es también un filtro para la tabla de contenido.' },
    'grp-th-group': { en: 'Group', nl: 'Groep', de: 'Gruppe', fr: 'Groupe', es: 'Grupo' },
    'grp-pct-total': { en: '% of total', nl: '% van totaal', de: '% der Summe', fr: '% du total', es: '% del total' },
    'grp-th-exts': { en: 'Exts', nl: 'Ext.', de: 'Erw.', fr: 'Ext.', es: 'Ext.' },
    'grp-editor-hint': { en: 'One extension per comma, space or line. An extension belongs to one group only — the last group that lists it wins. Anything unlisted, and every name without a suffix, counts as Other.', nl: 'Eén extensie per komma, spatie of regel. Een extensie hoort bij slechts één groep — de laatste groep die hem noemt wint. Alles wat niet genoemd is, en elke naam zonder extensie, telt als Other.', de: 'Eine Erweiterung pro Komma, Leerzeichen oder Zeile. Eine Erweiterung gehört nur einer Gruppe an — die letzte Gruppe, die sie nennt, gewinnt. Alles Ungenannte und jeder Name ohne Endung zählt als Other.', fr: 'Une extension par virgule, espace ou ligne. Une extension n’appartient qu’à un seul groupe — le dernier groupe qui la cite l’emporte. Tout ce qui n’est pas listé, et tout nom sans suffixe, compte comme Other.', es: 'Una extensión por coma, espacio o línea. Una extensión pertenece a un solo grupo: gana el último grupo que la incluye. Todo lo no listado, y cualquier nombre sin sufijo, cuenta como Other.' },
    'grp-apply': { en: 'Apply groups', nl: 'Groepen toepassen', de: 'Gruppen anwenden', fr: 'Appliquer les groupes', es: 'Aplicar grupos' },
    'grp-reset': { en: 'Reset to defaults', nl: 'Terugzetten naar standaard', de: 'Auf Standard zurücksetzen', fr: 'Rétablir les valeurs par défaut', es: 'Restablecer valores predeterminados' },
    'own-refresh': { en: 'Refresh owners', nl: 'Eigenaren vernieuwen', de: 'Besitzer aktualisieren', fr: 'Actualiser les propriétaires', es: 'Actualizar propietarios' },
    'own-refresh-title': { en: 'Ask the API for owner names again', nl: 'Vraag de API opnieuw om eigenaarnamen', de: 'Die API erneut nach Besitzernamen fragen', fr: 'Redemander les noms de propriétaire à l’API', es: 'Volver a pedir a la API los nombres de propietario' },
    'own-caption': { en: 'Space grouped by the owner of each item in the current folder.', nl: 'Ruimte gegroepeerd op eigenaar van elk item in de huidige map.', de: 'Speicher gruppiert nach dem Besitzer jedes Eintrags im aktuellen Ordner.', fr: 'Espace regroupé par le propriétaire de chaque élément du dossier actuel.', es: 'Espacio agrupado por el propietario de cada elemento de la carpeta actual.' },
    'own-th-owner': { en: 'Owner', nl: 'Eigenaar', de: 'Besitzer', fr: 'Propriétaire', es: 'Propietario' },
    'ages-cuts': { en: 'Cut points', nl: 'Grenswaarden', de: 'Grenzwerte', fr: 'Seuils', es: 'Puntos de corte' },
    'ages-first': { en: 'First age cut point in days', nl: 'Eerste leeftijdsgrens in dagen', de: 'Erste Altersgrenze in Tagen', fr: 'Premier seuil d’âge en jours', es: 'Primer punto de corte de antigüedad en días' },
    'ages-second': { en: 'Second age cut point in days', nl: 'Tweede leeftijdsgrens in dagen', de: 'Zweite Altersgrenze in Tagen', fr: 'Deuxième seuil d’âge en jours', es: 'Segundo punto de corte de antigüedad en días' },
    'ages-third': { en: 'Third age cut point in days', nl: 'Derde leeftijdsgrens in dagen', de: 'Dritte Altersgrenze in Tagen', fr: 'Troisième seuil d’âge en jours', es: 'Tercer punto de corte de antigüedad en días' },
    'ages-fourth': { en: 'Fourth age cut point in days', nl: 'Vierde leeftijdsgrens in dagen', de: 'Vierte Altersgrenze in Tagen', fr: 'Quatrième seuil d’âge en jours', es: 'Cuarto punto de corte de antigüedad en días' },
    'ages-days': { en: 'days', nl: 'dagen', de: 'Tage', fr: 'jours', es: 'días' },
    'ages-reset': { en: 'Reset', nl: 'Herstellen', de: 'Zurücksetzen', fr: 'Réinitialiser', es: 'Restablecer' },
    'ages-reset-title': { en: 'Back to 30 days, 1 year, 3 years, 5 years', nl: 'Terug naar 30 dagen, 1 jaar, 3 jaar, 5 jaar', de: 'Zurück zu 30 Tage, 1 Jahr, 3 Jahre, 5 Jahre', fr: 'Revenir à 30 jours, 1 an, 3 ans, 5 ans', es: 'Volver a 30 días, 1 año, 3 años, 5 años' },
    'th-age': { en: 'Age', nl: 'Leeftijd', de: 'Alter', fr: 'Âge', es: 'Antigüedad' },
    'th-path': { en: 'Path', nl: 'Pad', de: 'Pfad', fr: 'Chemin', es: 'Ruta' },
    'dup-min': { en: 'Minimum size', nl: 'Minimumgrootte', de: 'Mindestgröße', fr: 'Taille minimale', es: 'Tamaño mínimo' },
    'dup-find': { en: 'Find duplicates', nl: 'Duplicaten zoeken', de: 'Duplikate finden', fr: 'Trouver les doublons', es: 'Buscar duplicados' },
    'dup-th-group': { en: 'Group / path', nl: 'Groep / pad', de: 'Gruppe / Pfad', fr: 'Groupe / chemin', es: 'Grupo / ruta' },
    'dup-th-wasted': { en: 'Wasted', nl: 'Verspild', de: 'Verschwendet', fr: 'Gaspillé', es: 'Desperdiciado' },
    'diff-from': { en: 'From', nl: 'Van', de: 'Von', fr: 'De', es: 'Desde' },
    'diff-to': { en: 'to', nl: 'naar', de: 'bis', fr: 'à', es: 'a' },
    'diff-compare': { en: 'Compare', nl: 'Vergelijken', de: 'Vergleichen', fr: 'Comparer', es: 'Comparar' },
    'diff-snapshot': { en: 'Snapshot now', nl: 'Nu snapshot', de: 'Jetzt Snapshot', fr: 'Instantané maintenant', es: 'Instantánea ahora' },
    'diff-refresh': { en: 'Refresh', nl: 'Vernieuwen', de: 'Aktualisieren', fr: 'Actualiser', es: 'Actualizar' },
    'diff-th-delta': { en: 'Delta', nl: 'Verschil', de: 'Delta', fr: 'Écart', es: 'Delta' },
    'recent-title': { en: 'Scans in memory', nl: 'Scans in het geheugen', de: 'Scans im Speicher', fr: 'Analyses en mémoire', es: 'Análisis en memoria' },
    'recent-aria': { en: 'Recent scans', nl: 'Recente scans', de: 'Letzte Scans', fr: 'Analyses récentes', es: 'Análisis recientes' },
    'recent-empty': { en: 'No scans in memory yet.', nl: 'Nog geen scans in het geheugen.', de: 'Noch keine Scans im Speicher.', fr: 'Aucune analyse en mémoire pour l’instant.', es: 'Aún no hay análisis en memoria.' },
    'status-no-scan': { en: 'No scan', nl: 'Geen scan', de: 'Kein Scan', fr: 'Aucune analyse', es: 'Sin análisis' },
    'status-total': { en: 'Total', nl: 'Totaal', de: 'Gesamt', fr: 'Total', es: 'Total' },
    'status-free': { en: 'Free', nl: 'Vrij', de: 'Frei', fr: 'Libre', es: 'Libre' },
    'status-free-title': { en: 'Free space on the drive that was scanned', nl: 'Vrije ruimte op de gescande schijf', de: 'Freier Speicherplatz auf dem gescannten Laufwerk', fr: 'Espace libre sur le lecteur analysé', es: 'Espacio libre en la unidad analizada' },
    'status-hardlinks': { en: 'Hardlinks', nl: 'Hardlinks', de: 'Hardlinks', fr: 'Liens physiques', es: 'Enlaces físicos' },
    'status-hardlinks-title': { en: 'Space shared by hard links. Volundex counts it once.', nl: 'Ruimte die harde koppelingen delen. Volundex telt die één keer.', de: 'Speicherplatz, den sich Hardlinks teilen. Volundex zählt ihn einmal.', fr: 'Espace partagé par des liens physiques. Volundex ne le compte qu’une fois.', es: 'Espacio compartido por enlaces físicos. Volundex lo cuenta una sola vez.' },
    'status-hardlinks-names': { en: '{0} {0|extra name for a file that is|extra names for files that are} counted already', nl: '{0} {0|extra naam voor een bestand dat al is|extra namen voor bestanden die al zijn} geteld', de: '{0} {0|weiterer Name für eine bereits gezählte Datei|weitere Namen für bereits gezählte Dateien}', fr: '{0} {0|nom supplémentaire pour un fichier déjà compté|noms supplémentaires pour des fichiers déjà comptés}', es: '{0} {0|nombre adicional de un archivo ya contado|nombres adicionales de archivos ya contados}' },
    'status-nothing-selected': { en: 'Nothing selected', nl: 'Niets geselecteerd', de: 'Nichts ausgewählt', fr: 'Aucune sélection', es: 'Nada seleccionado' },
    'status-engine-idle': { en: 'engine —', nl: 'engine —', de: 'Engine —', fr: 'moteur —', es: 'motor —' },
    'status-errors-zero': { en: '0 errors', nl: '0 fouten', de: '0 Fehler', fr: '0 erreur', es: '0 errores' },
    'status-engine-fmt': { en: 'Engine {0}', nl: 'Engine {0}', de: 'Engine {0}', fr: 'Moteur {0}', es: 'Motor {0}' },
    'status-elapsed-fmt': { en: 'Elapsed {0}', nl: 'Verstreken {0}', de: 'Vergangen {0}', fr: 'Écoulé {0}', es: 'Transcurrido {0}' },
    'status-errors-one': { en: '{0} error', nl: '{0} fout', de: '{0} Fehler', fr: '{0} erreur', es: '{0} error' },
    'status-errors-many': { en: '{0} errors', nl: '{0} fouten', de: '{0} Fehler', fr: '{0} erreurs', es: '{0} errores' },
    'col-pct': { en: '% of parent', nl: '% van map', de: '% des Ordners', fr: '% du dossier', es: '% de carpeta' },
    'col-pct-folder': { en: '% of folder', nl: '% van map', de: '% des Ordners', fr: '% du dossier', es: '% de la carpeta' },
    'col-pct-scan': { en: '% of scan', nl: '% van scan', de: '% des Scans', fr: '% de l’analyse', es: '% del análisis' },
    'col-cost': { en: 'Est. cost', nl: 'Gesch. kosten', de: 'Gesch. Kosten', fr: 'Coût est.', es: 'Coste est.' },
    'col-attrs': { en: 'Attr', nl: 'Attr.', de: 'Attr.', fr: 'Attr.', es: 'Atrib.' },
    'col-flags': { en: 'Flags', nl: 'Vlaggen', de: 'Flags', fr: 'Indicateurs', es: 'Indicadores' },
    'loading-tree': { en: 'Loading the folder tree…', nl: 'Mappenboom laden…', de: 'Ordnerbaum wird geladen…', fr: 'Chargement de l’arborescence…', es: 'Cargando el árbol de carpetas…' },
    'tab-aria': { en: 'Scan {0}', nl: 'Scan {0}', de: 'Scan {0}', fr: 'Analyse {0}', es: 'Análisis {0}' },
    'tab-close-aria': { en: 'Close scan tab {0}', nl: 'Scantab {0} sluiten', de: 'Scan-Tab {0} schließen', fr: 'Fermer l’onglet d’analyse {0}', es: 'Cerrar pestaña de análisis {0}' },
    'tab-close-title': { en: 'Close this tab — the scan stays in the Scans list', nl: 'Deze tab sluiten — de scan blijft in de lijst Scans', de: 'Diesen Tab schließen — der Scan bleibt in der Liste Scans', fr: 'Fermer cet onglet — l’analyse reste dans la liste Analyses', es: 'Cerrar esta pestaña: el análisis permanece en la lista Análisis' },
    'scan-state-done': { en: 'done', nl: 'klaar', de: 'fertig', fr: 'terminé', es: 'terminado' },
    'scan-state-running': { en: 'running', nl: 'bezig', de: 'läuft', fr: 'en cours', es: 'en curso' },
    'scan-state-cancelled': { en: 'cancelled', nl: 'gestopt', de: 'abgebrochen', fr: 'annulé', es: 'cancelado' },
    'scan-state-error': { en: 'error', nl: 'fout', de: 'Fehler', fr: 'erreur', es: 'error' },
    'error-label': { en: 'Error', nl: 'Fout', de: 'Fehler', fr: 'Erreur', es: 'Error' },
    'scan-workspace': { en: 'Scan workspace', nl: 'Scanwerkruimte', de: 'Scan-Arbeitsbereich', fr: 'Espace de travail de l’analyse', es: 'Espacio de trabajo del análisis' },
    'help-reading': { en: ' — reading the local service…', nl: ' — lokale service lezen…', de: ' — lokaler Dienst wird gelesen…', fr: ' — lecture du service local…', es: ' — leyendo el servicio local…' },
    'estate-scanning': { en: 'Scanning {0}', nl: 'Bezig met scannen: {0}', de: 'Scan läuft: {0}', fr: 'Analyse de {0}', es: 'Analizando {0}' },
    'estate-scanning-body': { en: 'The counters above are live. Folders appear here as soon as their size is known.', nl: 'De tellers hierboven lopen mee. Mappen verschijnen hier zodra hun grootte bekend is.', de: 'Die Zähler oben laufen mit. Ordner erscheinen hier, sobald ihre Größe bekannt ist.', fr: 'Les compteurs ci-dessus sont en direct. Les dossiers apparaissent ici dès que leur taille est connue.', es: 'Los contadores de arriba son en vivo. Las carpetas aparecen aquí en cuanto se conoce su tamaño.' },
    'live-count': { en: '{0} so far', nl: 'tot nu toe {0}', de: 'bisher {0}', fr: '{0} jusqu’ici', es: '{0} hasta ahora' },
    'live-foot': { en: 'Still scanning · sizes keep growing until the scan finishes', nl: 'Scan loopt nog · groottes groeien tot de scan klaar is', de: 'Scan läuft noch · die Größen wachsen, bis der Scan fertig ist', fr: 'Analyse en cours · les tailles augmentent jusqu’à la fin de l’analyse', es: 'Análisis en curso · los tamaños crecen hasta que termine el análisis' },
    'ctx-aria': { en: 'Actions for {0}', nl: 'Acties voor {0}', de: 'Aktionen für {0}', fr: 'Actions pour {0}', es: 'Acciones para {0}' },
    'ctx-open': { en: 'Open folder', nl: 'Map openen', de: 'Ordner öffnen', fr: 'Ouvrir le dossier', es: 'Abrir carpeta' },
    'ctx-reveal': { en: 'Show in Explorer', nl: 'Tonen in Verkenner', de: 'Im Explorer anzeigen', fr: 'Afficher dans l’Explorateur', es: 'Mostrar en el Explorador' },
    'ctx-rescan': { en: 'Scan this folder', nl: 'Deze map scannen', de: 'Diesen Ordner scannen', fr: 'Analyser ce dossier', es: 'Analizar esta carpeta' },
    'ctx-reveal-failed': { en: 'Could not show it in Explorer: {0}', nl: 'Tonen in Verkenner is niet gelukt: {0}', de: 'Anzeigen im Explorer nicht möglich: {0}', fr: 'Impossible de l’afficher dans l’Explorateur : {0}', es: 'No se pudo mostrar en el Explorador: {0}' },
    'ctx-gone': { en: 'It no longer exists. Scan again to see the current state.', nl: 'Het bestaat niet meer. Scan opnieuw om de huidige stand te zien.', de: 'Es existiert nicht mehr. Scannen Sie erneut, um den aktuellen Stand zu sehen.', fr: 'Cet élément n’existe plus. Relancez l’analyse pour voir l’état actuel.', es: 'Ya no existe. Vuelva a analizar para ver el estado actual.' },
    'estate-nothing-filters': { en: 'Nothing here matches the filters', nl: 'Niets voldoet hier aan de filters', de: 'Nichts entspricht hier den Filtern', fr: 'Rien ne correspond aux filtres ici', es: 'Nada coincide aquí con los filtros' },
    'estate-filters-body': { en: '{0} {0|row is hidden|rows are hidden} by {1}.', nl: '{0} {0|rij is verborgen|rijen zijn verborgen} door {1}.', de: '{0} {0|Zeile wird durch|Zeilen werden durch} {1} ausgeblendet.', fr: '{0} {0|ligne est masquée|lignes sont masquées} par {1}.', es: '{0} {0|fila está oculta|filas están ocultas} por {1}.' },
    'estate-no-names': { en: 'No names match', nl: 'Geen namen gevonden', de: 'Keine Namen passen', fr: 'Aucun nom ne correspond', es: 'Ningún nombre coincide' },
    'estate-names-body': { en: 'Wildcards * and ? work here, and the minimum-size and age filters also apply to results.', nl: 'Jokertekens * en ? werken hier; de filters voor minimumgrootte en leeftijd gelden ook voor resultaten.', de: 'Wildcards * und ? funktionieren hier; die Filter für Mindestgröße und Alter gelten auch für Ergebnisse.', fr: 'Les jokers * et ? fonctionnent ici, et les filtres de taille minimale et d’âge s’appliquent aussi aux résultats.', es: 'Los comodines * y ? funcionan aquí, y los filtros de tamaño mínimo y antigüedad también se aplican a los resultados.' },
    'estate-clear-search': { en: 'Clear search', nl: 'Zoekopdracht wissen', de: 'Suche zurücksetzen', fr: 'Effacer la recherche', es: 'Borrar búsqueda' },
    'estate-no-contents': { en: 'No file contents match', nl: 'Geen bestandsinhoud gevonden', de: 'Keine Dateiinhalte passen', fr: 'Aucun contenu de fichier ne correspond', es: 'Ningún contenido de archivo coincide' },
    'estate-contents-body': { en: 'Content search reads at most 512 MiB per query and needs two or more characters.', nl: 'Inhoudszoeken leest maximaal 512 MiB per zoekopdracht en vereist twee of meer tekens.', de: 'Die Inhaltssuche liest höchstens 512 MiB pro Abfrage und benötigt mindestens zwei Zeichen.', fr: 'La recherche de contenu lit au plus 512 Mio par requête et exige deux caractères ou plus.', es: 'La búsqueda de contenido lee como máximo 512 MiB por consulta y necesita dos o más caracteres.' },
    'estate-no-descendants': { en: 'Nothing below this folder', nl: 'Niets onder deze map', de: 'Nichts unter diesem Ordner', fr: 'Rien sous ce dossier', es: 'Nada bajo esta carpeta' },
    'estate-descendants-body': { en: 'The descendant view keeps the largest 64 folders per level, 12 levels deep.', nl: 'De onderliggende weergave bewaart de grootste 64 mappen per niveau, 12 niveaus diep.', de: 'Die Nachfahren-Ansicht behält die größten 64 Ordner pro Ebene, 12 Ebenen tief.', fr: 'La vue des descendants conserve les 64 plus grands dossiers par niveau, sur 12 niveaux.', es: 'La vista de descendientes conserva las 64 carpetas mayores por nivel, 12 niveles de profundidad.' },
    'estate-back-folder': { en: 'Back to folder', nl: 'Terug naar map', de: 'Zurück zum Ordner', fr: 'Retour au dossier', es: 'Volver a la carpeta' },
    'estate-cant-read': { en: 'Could not read this folder', nl: 'Deze map kon niet worden gelezen', de: 'Dieser Ordner konnte nicht gelesen werden', fr: 'Impossible de lire ce dossier', es: 'No se pudo leer esta carpeta' },
    'estate-empty-folder': { en: 'This folder is empty', nl: 'Deze map is leeg', de: 'Dieser Ordner ist leer', fr: 'Ce dossier est vide', es: 'Esta carpeta está vacía' },
    'estate-empty-body': { en: 'No files or subfolders were found at this level.', nl: 'Er zijn geen bestanden of submappen op dit niveau gevonden.', de: 'Auf dieser Ebene wurden keine Dateien oder Unterordner gefunden.', fr: 'Aucun fichier ni sous-dossier à ce niveau.', es: 'No se encontraron archivos ni subcarpetas en este nivel.' },
    'estate-up-level': { en: 'Up one level', nl: 'Eén niveau omhoog', de: 'Eine Ebene nach oben', fr: 'Remonter d’un niveau', es: 'Subir un nivel' },
    'skip-link': { en: 'Skip to scan results', nl: 'Naar scanresultaten', de: 'Zu den Scan-Ergebnissen springen', fr: 'Aller aux résultats de l’analyse', es: 'Saltar a los resultados del análisis' },
    'scan-progress': { en: 'Scan progress', nl: 'Scanvoortgang', de: 'Scan-Fortschritt', fr: 'Progression de l’analyse', es: 'Progreso del análisis' },
    'side-panes': { en: 'Side panes', nl: 'Zijpanelen', de: 'Seitenbereiche', fr: 'Panneaux latéraux', es: 'Paneles laterales' },
    'search-view-aria': { en: 'Search and view controls', nl: 'Zoek- en weergavebediening', de: 'Such- und Anzeigesteuerung', fr: 'Recherche et contrôles d’affichage', es: 'Búsqueda y controles de vista' },
    'search-pop-aria': { en: 'Pinned and recent searches', nl: 'Vastgezette en recente zoekopdrachten', de: 'Angeheftete und letzte Suchanfragen', fr: 'Recherches épinglées et récentes', es: 'Búsquedas fijadas y recientes' },
    'search-history-aria': { en: 'Search history and pinned favourites', nl: 'Zoekgeschiedenis en vastgezette favorieten', de: 'Suchverlauf und angeheftete Favoriten', fr: 'Historique de recherche et favoris épinglés', es: 'Historial de búsqueda y favoritos fijados' },
    'table-columns-aria': { en: 'Table columns', nl: 'Tabelkolommen', de: 'Tabellenspalten', fr: 'Colonnes du tableau', es: 'Columnas de la tabla' },
    'folder-contents-aria': { en: 'Folder contents', nl: 'Mapinhoud', de: 'Ordnerinhalt', fr: 'Contenu du dossier', es: 'Contenido de la carpeta' },
    'tm-alt-aria': { en: 'Treemap tiles as a list', nl: 'Treemaptegels als lijst', de: 'Treemap-Kacheln als Liste', fr: 'Tuiles du treemap sous forme de liste', es: 'Mosaicos del treemap como lista' },
    'close': { en: 'Close', nl: 'Sluiten', de: 'Schließen', fr: 'Fermer', es: 'Cerrar' },
    'help-close-aria': { en: 'Close the About panel', nl: 'Het Over-paneel sluiten', de: 'Den Über-Bereich schließen', fr: 'Fermer le panneau À propos', es: 'Cerrar el panel Acerca de' },
    'help-key-slash': { en: 'Focus the search field when you are not typing in a field (can be turned off above)', nl: 'Zet de cursor in het zoekveld wanneer u niet in een veld typt (hierboven uit te schakelen)', de: 'Den Fokus in das Suchfeld setzen, wenn Sie nicht in einem Feld tippen (oben abschaltbar)', fr: 'Placer le focus dans le champ de recherche lorsque vous ne saisissez pas dans un champ (désactivable ci-dessus)', es: 'Llevar el foco al campo de búsqueda cuando no esté escribiendo en un campo (se puede desactivar arriba)' },
    'toast-copied': { en: 'Copied to clipboard', nl: 'Gekopieerd naar klembord', de: 'In die Zwischenablage kopiert', fr: 'Copié dans le presse-papiers', es: 'Copiado al portapapeles' },
    'toast-copy-manual': { en: 'Could not copy — select the path manually', nl: 'Kon niet kopiëren — selecteer het pad handmatig', de: 'Kopieren fehlgeschlagen — Pfad bitte manuell markieren', fr: 'Copie impossible — sélectionnez le chemin manuellement', es: 'No se pudo copiar — selecciona la ruta manualmente' },
    'toast-nothing-copy': { en: 'Nothing to copy — the view has no rows', nl: 'Niets om te kopiëren — de weergave heeft geen rijen', de: 'Nichts zu kopieren — die Ansicht hat keine Zeilen', fr: 'Rien à copier — la vue ne contient aucune ligne', es: 'Nada que copiar — la vista no tiene filas' },
    'toast-copied-rows': { en: '{0} copied as TSV', nl: '{0} gekopieerd als TSV', de: '{0} als TSV kopiert', fr: '{0} copié(s) en TSV', es: '{0} copiado(s) como TSV' },
    'toast-copied-rows-from': { en: '{0} copied as TSV from {1}', nl: '{0} gekopieerd als TSV uit {1}', de: '{0} als TSV kopiert aus {1}', fr: '{0} copié(s) en TSV depuis {1}', es: '{0} copiado(s) como TSV desde {1}' },
    'toast-copy-unavailable': { en: 'Could not copy — the clipboard is unavailable', nl: 'Kon niet kopiëren — het klembord is niet beschikbaar', de: 'Kopieren fehlgeschlagen — die Zwischenablage ist nicht verfügbar', fr: 'Copie impossible — le presse-papiers est indisponible', es: 'No se pudo copiar — el portapapeles no está disponible' },
    'what-selection': { en: 'the selection', nl: 'de selectie', de: 'die Auswahl', fr: 'la sélection', es: 'la selección' },
    'what-view': { en: 'this view', nl: 'deze weergave', de: 'diese Ansicht', fr: 'cette vue', es: 'esta vista' },
    'row-one': { en: 'row', nl: 'rij', de: 'Zeile', fr: 'ligne', es: 'fila' },
    'row-many': { en: 'rows', nl: 'rijen', de: 'Zeilen', fr: 'lignes', es: 'filas' },
    'toast-tab-closed': { en: 'Closed tab {0}', nl: 'Tab {0} gesloten', de: 'Tab {0} geschlossen', fr: 'Onglet {0} fermé', es: 'Pestaña {0} cerrada' },
    'toast-tab-closed-kept': { en: 'Closed tab {0} — scan kept in memory', nl: 'Tab {0} gesloten — scan blijft in het geheugen', de: 'Tab {0} geschlossen — Scan bleibt im Speicher', fr: 'Onglet {0} fermé — analyse conservée en mémoire', es: 'Pestaña {0} cerrada — análisis conservado en memoria' },
    'toast-scan-finished': { en: 'Scan finished — {0} {0|file|files}, {1} in {2}', nl: 'Scan voltooid — {0} {0|bestand|bestanden}, {1} in {2}', de: 'Scan beendet — {0} {0|Datei|Dateien}, {1} in {2}', fr: 'Analyse terminée — {0} {0|fichier|fichiers}, {1} en {2}', es: 'Análisis terminado — {0} {0|archivo|archivos}, {1} en {2}' },
    'toast-scan-cancelled': { en: 'Scan cancelled', nl: 'Scan geannuleerd', de: 'Scan abgebrochen', fr: 'Analyse annulée', es: 'Análisis cancelado' },
    'toast-enter-path': { en: 'Enter a folder or volume path', nl: 'Voer een map- of volumepad in', de: 'Geben Sie einen Ordner- oder Volumepfad ein', fr: 'Saisissez un chemin de dossier ou de volume', es: 'Introduce una ruta de carpeta o volumen' },
    'toast-scan-started': { en: 'Scan started — {0} ({1})', nl: 'Scan gestart — {0} ({1})', de: 'Scan gestartet — {0} ({1})', fr: 'Analyse lancée — {0} ({1})', es: 'Análisis iniciado — {0} ({1})' },
    'err-missing-target': { en: 'Folder or file not found. Check the path and try again.', nl: 'Map of bestand niet gevonden. Controleer het pad en probeer het opnieuw.', de: 'Ordner oder Datei nicht gefunden. Prüfen Sie den Pfad und versuchen Sie es erneut.', fr: 'Dossier ou fichier introuvable. Vérifiez le chemin et réessayez.', es: 'No se encontró la carpeta o el archivo. Comprueba la ruta e inténtalo de nuevo.' },
    'err-access-denied': { en: 'Access denied reading this folder. Run Volundex as administrator or choose a folder you can read.', nl: 'Geen toegang tot deze map. Voer Volundex als administrator uit of kies een map die u kunt lezen.', de: 'Zugriff auf diesen Ordner verweigert. Führen Sie Volundex als Administrator aus oder wählen Sie einen lesbaren Ordner.', fr: 'Accès refusé à ce dossier. Exécutez Volundex en administrateur ou choisissez un dossier lisible.', es: 'Acceso denegado a esta carpeta. Ejecuta Volundex como administrador o elige una carpeta legible.' },
    'toast-scan-cancelling': { en: 'Cancelling scan…', nl: 'Scan wordt geannuleerd…', de: 'Scan wird abgebrochen…', fr: 'Annulation de l’analyse…', es: 'Cancelando el análisis…' },
    'toast-folder-load-failed': { en: 'Could not load folder: {0}', nl: 'Kon map niet laden: {0}', de: 'Ordner konnte nicht geladen werden: {0}', fr: 'Impossible de charger le dossier : {0}', es: 'No se pudo cargar la carpeta: {0}' },
    'toast-export-nothing': { en: 'Nothing to export yet — finish a scan first', nl: 'Niets om te exporteren — voltooi eerst een scan', de: 'Noch nichts zu exportieren — schließen Sie zuerst einen Scan ab', fr: 'Rien à exporter — terminez d’abord une analyse', es: 'Nada que exportar — termina primero un análisis' },
    'toast-chart-too-small': { en: 'The chart is too small to export', nl: 'De grafiek is te klein om te exporteren', de: 'Das Diagramm ist zu klein zum Exportieren', fr: 'Le graphique est trop petit pour être exporté', es: 'El gráfico es demasiado pequeño para exportarlo' },
    'toast-chart-render-failed': { en: 'Could not render the chart: {0}', nl: 'Kon de grafiek niet tekenen: {0}', de: 'Diagramm konnte nicht gezeichnet werden: {0}', fr: 'Impossible de dessiner le graphique : {0}', es: 'No se pudo dibujar el gráfico: {0}' },
    'toast-chart-encode-failed': { en: 'Could not encode the chart as PNG', nl: 'Kon de grafiek niet als PNG coderen', de: 'Diagramm konnte nicht als PNG kodiert werden', fr: 'Impossible d’encoder le graphique en PNG', es: 'No se pudo codificar el gráfico como PNG' },
    'toast-download-prep-failed': { en: 'Could not prepare the download', nl: 'Kon de download niet voorbereiden', de: 'Download konnte nicht vorbereitet werden', fr: 'Impossible de préparer le téléchargement', es: 'No se pudo preparar la descarga' },
    'toast-png-saved': { en: 'Saved {0} · {1}×{2} px', nl: 'Opgeslagen {0} · {1}×{2} px', de: 'Gespeichert {0} · {1}×{2} px', fr: 'Enregistré {0} · {1}×{2} px', es: 'Guardado {0} · {1}×{2} px' },
    'toast-bad-threshold': { en: 'Threshold must be a size such as 500M, 1G or 1.5T', nl: 'Drempel moet een grootte zijn zoals 500M, 1G of 1,5T', de: 'Schwellenwert muss eine Größe wie 500M, 1G oder 1,5T sein', fr: 'Le seuil doit être une taille comme 500M, 1G ou 1,5T', es: 'El umbral debe ser un tamaño como 500M, 1G o 1,5T' },
    'toast-no-prev-scan': { en: 'No previous scan of this folder to compare against', nl: 'Geen eerdere scan van deze map om mee te vergelijken', de: 'Kein früherer Scan dieses Ordners zum Vergleichen', fr: 'Aucune analyse antérieure de ce dossier à comparer', es: 'No hay un análisis anterior de esta carpeta para comparar' },
    'toast-prev-scan-failed': { en: 'Could not read the previous scan for comparison', nl: 'Kon de eerdere scan niet lezen voor vergelijking', de: 'Früheren Scan konnte nicht zum Vergleich gelesen werden', fr: 'Impossible de lire l’analyse antérieure pour comparaison', es: 'No se pudo leer el análisis anterior para comparar' },
    'toast-scan-first': { en: 'Scan something first', nl: 'Scan eerst iets', de: 'Scannen Sie zuerst etwas', fr: 'Lancez d’abord une analyse', es: 'Analiza algo primero' },
    'toast-enter-size': { en: 'Enter a size such as 1G or 250M', nl: 'Voer een grootte in zoals 1G of 250M', de: 'Geben Sie eine Größe wie 1G oder 250M ein', fr: 'Saisissez une taille comme 1G ou 250M', es: 'Introduce un tamaño como 1G o 250M' },
    'toast-groups-saved': { en: 'File-type groups saved', nl: 'Bestandstypegroepen opgeslagen', de: 'Dateitypgruppen gespeichert', fr: 'Groupes de types de fichiers enregistrés', es: 'Grupos de tipos de archivo guardados' },
    'toast-groups-reset': { en: 'File-type groups reset to defaults', nl: 'Bestandstypegroepen teruggezet naar standaard', de: 'Dateitypgruppen auf Standard zurückgesetzt', fr: 'Groupes de types de fichiers réinitialisés', es: 'Grupos de tipos de archivo restablecidos' },
    'toast-history-cleared': { en: 'Search history cleared — pinned searches stay', nl: 'Zoekgeschiedenis gewist — vastgezette zoekopdrachten blijven', de: 'Suchverlauf gelöscht — angeheftete Suchanfragen bleiben', fr: 'Historique de recherche effacé — les recherches épinglées restent', es: 'Historial de búsqueda borrado — las búsquedas fijadas permanecen' },
    'toast-snapshot-saved': { en: 'Snapshot saved: {0}', nl: 'Snapshot opgeslagen: {0}', de: 'Snapshot gespeichert: {0}', fr: 'Instantané enregistré : {0}', es: 'Instantánea guardada: {0}' },
    'toast-pick-two-snapshots': { en: 'Pick two snapshots', nl: 'Kies twee snapshots', de: 'Wählen Sie zwei Snapshots', fr: 'Choisissez deux instantanés', es: 'Elige dos instantáneas' },
    'toast-view-reset': { en: 'View reset — panes, columns and dock back to defaults', nl: 'Weergave hersteld — panelen, kolommen en dock terug naar standaard', de: 'Ansicht zurückgesetzt — Bereiche, Spalten und Dock auf Standard', fr: 'Vue réinitialisée — panneaux, colonnes et dock par défaut', es: 'Vista restablecida — paneles, columnas y dock a los valores predeterminados' },
    'toast-interface': { en: 'Interface: {0}', nl: 'Interface: {0}', de: 'Oberfläche: {0}', fr: 'Interface : {0}', es: 'Interfaz: {0}' },
    'toast-tile-groups': { en: 'That tile groups {0}. Zoom into the folder to see them.', nl: 'Die tegel groepeert {0}. Zoom in de map om ze te zien.', de: 'Diese Kachel gruppiert {0}. Zoomen Sie in den Ordner, um sie zu sehen.', fr: 'Cette tuile regroupe {0}. Zoomez dans le dossier pour les voir.', es: 'Ese mosaico agrupa {0}. Amplía la carpeta para verlos.' },
    'toast-age-cuts': { en: 'Cut points must be whole days, in ascending order', nl: 'Grenzen moeten hele dagen zijn, in oplopende volgorde', de: 'Grenzwerte müssen ganze Tage in aufsteigender Reihenfolge sein', fr: 'Les seuils doivent être des jours entiers, par ordre croissant', es: 'Los cortes deben ser días enteros, en orden ascendente' },
    'http-400': { en: 'check the value you entered (path, size or query) and try again', nl: 'controleer de ingevoerde waarde (pad, grootte of zoekopdracht) en probeer opnieuw', de: 'prüfen Sie die Eingabe (Pfad, Größe oder Suche) und versuchen Sie es erneut', fr: 'vérifiez la valeur saisie (chemin, taille ou requête) et réessayez', es: 'comprueba el valor introducido (ruta, tamaño o consulta) e inténtalo de nuevo' },
    'http-401': { en: 'not signed in — enter the access token or start Volundex again', nl: 'niet aangemeld — voer het toegangstoken in of start Volundex opnieuw', de: 'nicht angemeldet — geben Sie das Zugriffstoken ein oder starten Sie Volundex neu', fr: 'non connecté — saisissez le jeton d’accès ou redémarrez Volundex', es: 'sin iniciar sesión: introduzca el token de acceso o vuelva a iniciar Volundex' },
    'http-403': { en: 'the page origin was refused — open the UI through the http://127.0.0.1 link from `volundex serve`, not localhost or a different port', nl: 'de herkomst van de pagina is geweigerd — open de UI via de http://127.0.0.1-link van `volundex serve`, niet via localhost of een andere poort', de: 'der Seitenursprung wurde abgelehnt — öffnen Sie die Oberfläche über den http://127.0.0.1-Link von `volundex serve`, nicht über localhost oder einen anderen Port', fr: 'l’origine de la page a été refusée — ouvrez l’interface via le lien http://127.0.0.1 de `volundex serve`, pas via localhost ni un autre port', es: 'el origen de la página fue rechazado — abre la interfaz mediante el enlace http://127.0.0.1 de `volundex serve`, no por localhost ni otro puerto' },
    'http-404': { en: 'that scan or view is gone — start a new scan or pick another one from the Scans list', nl: 'die scan of weergave bestaat niet meer — start een nieuwe scan of kies een andere uit de lijst Scans', de: 'dieser Scan oder diese Ansicht ist weg — starten Sie einen neuen Scan oder wählen Sie einen anderen aus der Scanliste', fr: 'cette analyse ou vue n’existe plus — lancez une nouvelle analyse ou choisissez-en une autre dans la liste', es: 'ese análisis o vista ya no existe — inicia un nuevo análisis o elige otro de la lista' },
    'http-409': { en: 'the service refused that because of a conflict — stop the running scan first', nl: 'de service weigerde dat vanwege een conflict — stop eerst de lopende scan', de: 'der Dienst lehnte das wegen eines Konflikts ab — stoppen Sie zuerst den laufenden Scan', fr: 'le service a refusé en raison d’un conflit — arrêtez d’abord l’analyse en cours', es: 'el servicio lo rechazó por un conflicto — detén primero el análisis en curso' },
    'http-500': { en: 'the service hit an internal error — check the terminal running `volundex serve`', nl: 'de service kreeg een interne fout — controleer de terminal waarin `volundex serve` draait', de: 'der Dienst hatte einen internen Fehler — prüfen Sie das Terminal, in dem `volundex serve` läuft', fr: 'le service a rencontré une erreur interne — vérifiez le terminal qui exécute `volundex serve`', es: 'el servicio sufrió un error interno — comprueba el terminal que ejecuta `volundex serve`' },
    'http-503': { en: 'the service is busy — wait a moment and retry', nl: 'de service is bezet — wacht even en probeer opnieuw', de: 'der Dienst ist beschäftigt — warten Sie einen Moment und versuchen Sie es erneut', fr: 'le service est occupé — patientez un instant et réessayez', es: 'el servicio está ocupado — espera un momento y vuelve a intentarlo' },
    'err-unknown': { en: 'Unknown error', nl: 'Onbekende fout', de: 'Unbekannter Fehler', fr: 'Erreur inconnue', es: 'Error desconocido' },
    'err-request-failed': { en: 'Request failed', nl: 'Verzoek mislukt', de: 'Anfrage fehlgeschlagen', fr: 'Échec de la requête', es: 'Error en la solicitud' },
    'err-size-format': { en: 'Enter a size such as 500M, 1,5G or 1.5T', nl: 'Voer een grootte in zoals 500M, 1,5G of 1.5T', de: 'Geben Sie eine Größe wie 500M, 1,5G oder 1.5T ein', fr: 'Saisissez une taille comme 500M, 1,5G ou 1.5T', es: 'Introduce un tamaño como 500M, 1,5G o 1.5T' },
    'find-need-chars': { en: '2+ chars', nl: '2+ tekens', de: '2+ Zeichen', fr: '2+ caractères', es: '2+ caracteres' },
    'find-need-chars-title': { en: 'Content search needs at least two characters', nl: 'Zoeken in inhoud vereist minstens twee tekens', de: 'Die Inhaltssuche benötigt mindestens zwei Zeichen', fr: 'La recherche de contenu demande au moins deux caractères', es: 'La búsqueda de contenido necesita al menos dos caracteres' },
    'find-hits-one': { en: '{0} hit', nl: '{0} treffer', de: '{0} Treffer', fr: '{0} résultat', es: '{0} coincidencia' },
    'find-hits-many': { en: '{0} hits', nl: '{0} treffers', de: '{0} Treffer', fr: '{0} résultats', es: '{0} coincidencias' },
    'find-failed': { en: 'Search failed: {0}', nl: 'Zoeken mislukt: {0}', de: 'Suche fehlgeschlagen: {0}', fr: 'Échec de la recherche : {0}', es: 'Error de búsqueda: {0}' },
    'confirm-reset-view': { en: 'Reset the panes, dock and table columns to their default layout?', nl: 'Panelen, dock en tabelkolommen terugzetten naar de standaardindeling?', de: 'Bereiche, Dock und Tabellenspalten auf das Standardlayout zurücksetzen?', fr: 'Réinitialiser les panneaux, le dock et les colonnes du tableau ?', es: '¿Restablecer los paneles, el dock y las columnas de la tabla a su diseño predeterminado?' },
    'confirm-groups-reset': { en: 'Reset the file-type groups to the built-in defaults? Custom mappings will be lost.', nl: 'Bestandstypegroepen terugzetten naar de ingebouwde standaard? Aangepaste indelingen gaan verloren.', de: 'Dateitypgruppen auf die eingebauten Standardwerte zurücksetzen? Eigene Zuordnungen gehen verloren.', fr: 'Réinitialiser les groupes de types de fichiers ? Les associations personnalisées seront perdues.', es: '¿Restablecer los grupos de tipos de archivo a los valores integrados? Se perderán las asignaciones personalizadas.' },
    'confirm-stop-scan': { en: 'Stop this scan? What it has found so far is not kept.', nl: 'Deze scan stoppen? Wat tot nu toe is gevonden, wordt niet bewaard.', de: 'Diesen Scan stoppen? Was bisher gefunden wurde, wird nicht behalten.', fr: 'Arrêter cette analyse ? Les résultats obtenus jusqu’ici ne sont pas conservés.', es: '¿Detener este análisis? Lo encontrado hasta ahora no se conserva.' },
    'confirm-stop-yes': { en: 'Stop scan', nl: 'Scan stoppen', de: 'Scan stoppen', fr: 'Arrêter l’analyse', es: 'Detener el análisis' },
    'confirm-stop-no': { en: 'Keep scanning', nl: 'Doorgaan met scannen', de: 'Weiter scannen', fr: 'Continuer l’analyse', es: 'Seguir analizando' },
    'confirm-reset-yes': { en: 'Reset', nl: 'Herstellen', de: 'Zurücksetzen', fr: 'Réinitialiser', es: 'Restablecer' },
    'confirm-cancel': { en: 'Cancel', nl: 'Annuleren', de: 'Abbrechen', fr: 'Annuler', es: 'Cancelar' },
    'diff-load-failed': { en: 'Could not load snapshots — {0}', nl: 'Kon snapshots niet laden — {0}', de: 'Snapshots konnten nicht geladen werden — {0}', fr: 'Impossible de charger les instantanés — {0}', es: 'No se pudieron cargar las instantáneas — {0}' },
    'diff-retry': { en: 'Retry', nl: 'Opnieuw proberen', de: 'Erneut versuchen', fr: 'Réessayer', es: 'Reintentar' },
    'diff-no-snapshots': { en: 'No snapshots yet. Use “Snapshot now” to record this scan, then scan again later and compare.', nl: 'Nog geen snapshots. Gebruik “Snapshot nu” om deze scan vast te leggen, scan later opnieuw en vergelijk.', de: 'Noch keine Snapshots. Mit “Snapshot jetzt” diesen Scan aufzeichnen, später erneut scannen und vergleichen.', fr: 'Aucun instantané. Utilisez « Instantané maintenant » pour enregistrer cette analyse, relancez plus tard et comparez.', es: 'Aún no hay instantáneas. Usa “Instantánea ahora” para registrar este análisis, vuelve a analizar más tarde y compara.' },
    'diff-no-snapshot-option': { en: 'no snapshots yet', nl: 'nog geen snapshots', de: 'noch keine Snapshots', fr: 'aucun instantané', es: 'aún no hay instantáneas' },
    'tip-share-scan': { en: 'Share of the whole scan', nl: 'Aandeel van de hele scan', de: 'Anteil am gesamten Scan', fr: 'Part de l’analyse complète', es: 'Parte del análisis completo' },
    'tip-folder': { en: 'Folder', nl: 'Map', de: 'Ordner', fr: 'Dossier', es: 'Carpeta' },
    'tip-no-attrs': { en: 'No compressed, sparse or hidden attribute', nl: 'Geen gecomprimeerd-, sparse- of verborgen-attribuut', de: 'Kein komprimiertes, Sparse- oder Versteckt-Attribut', fr: 'Aucun attribut compressé, sparse ou caché', es: 'Sin atributo comprimido, disperso u oculto' },
    'tip-folder-attrs': { en: 'Folder — no compressed, sparse or hidden attribute', nl: 'Map — geen gecomprimeerd-, sparse- of verborgen-attribuut', de: 'Ordner — kein komprimiertes, Sparse- oder Versteckt-Attribut', fr: 'Dossier — aucun attribut compressé, sparse ou caché', es: 'Carpeta — sin atributo comprimido, disperso u oculto' },
    'tip-cost-estimate': { en: 'Estimate — {0} allocated bytes × {1}/GB (1 GB = 10⁹ bytes) = {2}. Not a bill.', nl: 'Schatting — {0} toegewezen bytes × {1}/GB (1 GB = 10⁹ bytes) = {2}. Geen factuur.', de: 'Schätzung — {0} zugewiesene Bytes × {1}/GB (1 GB = 10⁹ Bytes) = {2}. Keine Rechnung.', fr: 'Estimation — {0} octets alloués × {1}/Go (1 Go = 10⁹ octets) = {2}. Pas une facture.', es: 'Estimación — {0} bytes asignados × {1}/GB (1 GB = 10⁹ bytes) = {2}. No es una factura.' },
    'tip-cost-set-price': { en: 'Set a price per GB in the toolbar to estimate cost', nl: 'Stel een prijs per GB in de werkbalk in om de kosten te schatten', de: 'Legen Sie einen Preis pro GB in der Symbolleiste fest, um die Kosten zu schätzen', fr: 'Définissez un prix par Go dans la barre d’outils pour estimer le coût', es: 'Define un precio por GB en la barra de herramientas para estimar el coste' },
    'tip-alloc-unknown': { en: 'Allocated size unknown', nl: 'Toegewezen grootte onbekend', de: 'Zugewiesene Größe unbekannt', fr: 'Taille allouée inconnue', es: 'Tamaño asignado desconocido' },
    'tip-alloc-bytes': { en: '{0} bytes allocated', nl: '{0} bytes toegewezen', de: '{0} Bytes zugewiesen', fr: '{0} octets alloués', es: '{0} bytes asignados' },
    'tip-files-count': { en: '{0} {0|file|files}', nl: '{0} {0|bestand|bestanden}', de: '{0} {0|Datei|Dateien}', fr: '{0} {0|fichier|fichiers}', es: '{0} {0|archivo|archivos}' },
    'tip-files-dirs-only': { en: 'Files are only counted for folders', nl: 'Bestanden worden alleen voor mappen geteld', de: 'Dateien werden nur für Ordner gezählt', fr: 'Les fichiers ne sont comptés que pour les dossiers', es: 'Los archivos solo se cuentan para carpetas' },
    'tip-folders-count': { en: '{0} {0|folder|folders}', nl: '{0} {0|map|mappen}', de: '{0} Ordner', fr: '{0} {0|dossier|dossiers}', es: '{0} {0|carpeta|carpetas}' },
    'tip-folders-dirs-only': { en: 'Folders are only counted for folders', nl: 'Mappen worden alleen voor mappen geteld', de: 'Ordner werden nur für Ordner gezählt', fr: 'Les dossiers ne sont comptés que pour les dossiers', es: 'Las carpetas solo se cuentan para carpetas' },
    'tip-owner-unknown': { en: 'Owner unknown', nl: 'Eigenaar onbekend', de: 'Besitzer unbekannt', fr: 'Propriétaire inconnu', es: 'Propietario desconocido' },
    'tip-modified-unknown': { en: 'Modified time unknown', nl: 'Wijzigingstijd onbekend', de: 'Änderungszeit unbekannt', fr: 'Date de modification inconnue', es: 'Fecha de modificación desconocida' },
    'tip-pct-folder': { en: '{0} of the current folder', nl: '{0} van de huidige map', de: '{0} des aktuellen Ordners', fr: '{0} du dossier actuel', es: '{0} de la carpeta actual' },
    'tip-no-flags': { en: 'no attributes', nl: 'geen attributen', de: 'keine Attribute', fr: 'aucun attribut', es: 'sin atributos' },
    'tip-rate-avg': { en: 'Average over the whole scan: {0} files/s', nl: 'Gemiddelde over de hele scan: {0} bestanden/s', de: 'Durchschnitt über den gesamten Scan: {0} Dateien/s', fr: 'Moyenne sur toute l’analyse : {0} fichiers/s', es: 'Promedio de todo el análisis: {0} archivos/s' },
    'tip-rate-live': { en: 'Files per second: {0}', nl: 'Bestanden per seconde: {0}', de: 'Dateien pro Sekunde: {0}', fr: 'Fichiers par seconde : {0}', es: 'Archivos por segundo: {0}' },
    'tip-not-running': { en: 'not running', nl: 'niet actief', de: 'läuft nicht', fr: 'inactif', es: 'inactivo' },
    'tip-files-scanned': { en: 'Files scanned: {0}', nl: 'Bestanden gescand: {0}', de: 'Gescannte Dateien: {0}', fr: 'Fichiers analysés : {0}', es: 'Archivos analizados: {0}' },
    'tip-dirs-scanned': { en: 'Folders scanned: {0}', nl: 'Mappen gescand: {0}', de: 'Gescannte Ordner: {0}', fr: 'Dossiers analysés : {0}', es: 'Carpetas analizadas: {0}' },
    'tip-total-size': { en: 'Total size: {0}', nl: 'Totale grootte: {0}', de: 'Gesamtgröße: {0}', fr: 'Taille totale : {0}', es: 'Tamaño total: {0}' },
    'tip-scan-engine': { en: 'Scan engine: {0}', nl: 'Scanengine: {0}', de: 'Scan-Engine: {0}', fr: 'Moteur d’analyse : {0}', es: 'Motor de análisis: {0}' },
    'tip-elapsed': { en: 'Elapsed: {0}', nl: 'Verstreken: {0}', de: 'Vergangen: {0}', fr: 'Écoulé : {0}', es: 'Transcurrido: {0}' },
    'tip-unknown': { en: 'unknown', nl: 'onbekend', de: 'unbekannt', fr: 'inconnu', es: 'desconocido' },
    'tip-errors': { en: 'Entries that could not be read (access denied or vanished)', nl: 'Items die niet gelezen konden worden (geen toegang of verdwenen)', de: 'Einträge, die nicht gelesen werden konnten (Zugriff verweigert oder verschwunden)', fr: 'Entrées illisibles (accès refusé ou disparues)', es: 'Entradas que no se pudieron leer (acceso denegado o desaparecidas)' },
    'tip-load-more': { en: 'Load the next page of direct children', nl: 'De volgende pagina met directe onderliggende items laden', de: 'Die nächste Seite direkter Unterelemente laden', fr: 'Charger la page suivante des enfants directs', es: 'Cargar la página siguiente de hijos directos' },
    'tip-size-colour': { en: 'Number {0} by size in this folder', nl: 'Nummer {0} op grootte in deze map', de: 'Nummer {0} nach Größe in diesem Ordner', fr: 'Numéro {0} par taille dans ce dossier', es: 'Número {0} por tamaño en esta carpeta' },
    'tip-grey-other': { en: 'Everything smaller than the first eight', nl: 'Alles wat kleiner is dan de eerste acht', de: 'Alles, was kleiner ist als die ersten acht', fr: 'Tout ce qui est plus petit que les huit premiers', es: 'Todo lo que es menor que los ocho primeros' },
    'tip-tm-export-on': { en: 'Download this chart as a PNG at {0}× ({1}×{2} px)', nl: 'Deze grafiek downloaden als PNG op {0}× ({1}×{2} px)', de: 'Dieses Diagramm als PNG mit {0}× herunterladen ({1}×{2} px)', fr: 'Télécharger ce graphique en PNG à {0}× ({1}×{2} px)', es: 'Descargar este gráfico como PNG a {0}× ({1}×{2} px)' },
    'tip-tm-export-off': { en: 'Nothing to export yet', nl: 'Nog niets te exporteren', de: 'Noch nichts zu exportieren', fr: 'Rien à exporter pour l’instant', es: 'Nada que exportar aún' },
    'tip-insp-share-bytes': { en: '{0} of {1} bytes in this scan', nl: '{0} van {1} bytes in deze scan', de: '{0} von {1} Bytes in diesem Scan', fr: '{0} sur {1} octets dans cette analyse', es: '{0} de {1} bytes en este análisis' },
    'tip-insp-share-total': { en: 'Share of the scan total', nl: 'Aandeel van het scan-totaal', de: 'Anteil am Scan-Gesamt', fr: 'Part du total de l’analyse', es: 'Parte del total del análisis' },
    'tip-insp-files': { en: '{0} {0|file|files} in this folder tree', nl: '{0} {0|bestand|bestanden} in deze mapstructuur', de: '{0} {0|Datei|Dateien} in diesem Ordnerbaum', fr: '{0} {0|fichier|fichiers} dans cette arborescence', es: '{0} {0|archivo|archivos} en este árbol de carpetas' },
    'tip-col-drag': { en: 'Drag to resize · double-click to reset', nl: 'Sleep om te schalen · dubbelklik om te resetten', de: 'Ziehen zum Größenändern · Doppelklick zum Zurücksetzen', fr: 'Glisser pour redimensionner · double-clic pour réinitialiser', es: 'Arrastra para redimensionar · doble clic para restablecer' },
    'tip-hl-note': { en: 'Bold: rows ≥ {0}. Compressed/sparse: {1} — the flag word, or allocated < logical for a file. Long path: {2} — over {3} characters. The legend is the switch, and the choice survives a reload.', nl: 'Vet: rijen ≥ {0}. Gecomprimeerd/sparse: {1} — het vlagwoord, of toegewezen < logisch voor een bestand. Lang pad: {2} — meer dan {3} tekens. De legenda is de schakelaar en de keuze blijft na herladen.', de: 'Fett: Zeilen ≥ {0}. Komprimiert/Sparse: {1} — das Flag-Wort oder zugewiesen < logisch bei einer Datei. Langer Pfad: {2} — über {3} Zeichen. Die Legende ist der Schalter, und die Wahl bleibt nach dem Neuladen erhalten.', fr: 'Gras : lignes ≥ {0}. Compressé/sparse : {1} — le mot d’attributs, ou alloué < logique pour un fichier. Chemin long : {2} — plus de {3} caractères. La légende est l’interrupteur et le choix survit au rechargement.', es: 'Negrita: filas ≥ {0}. Comprimido/disperso: {1} — la palabra de atributos, o asignado < lógico en un archivo. Ruta larga: {2} — más de {3} caracteres. La leyenda es el interruptor y la elección sobrevive a la recarga.' },
    'tip-hl-btn': { en: 'Highlight rules and their legend — {0} of 3 on', nl: 'Markeringsregels en hun legenda — {0} van 3 aan', de: 'Hervorhebungsregeln und ihre Legende — {0} von 3 an', fr: 'Règles de surbrillance et légende — {0} sur 3 actives', es: 'Reglas de resaltado y su leyenda — {0} de 3 activas' },
    'tip-col-btn': { en: 'Show or hide table columns — {0} shown', nl: 'Tabelkolommen tonen of verbergen — {0} zichtbaar', de: 'Tabellenspalten ein- oder ausblenden — {0} sichtbar', fr: 'Afficher ou masquer les colonnes — {0} affichée(s)', es: 'Mostrar u ocultar columnas de la tabla — {0} visibles' },
    'tip-size-unknown': { en: 'Size unknown', nl: 'Grootte onbekend', de: 'Größe unbekannt', fr: 'Taille inconnue', es: 'Tamaño desconocido' },
    'tip-size-bytes': { en: '{0} bytes', nl: '{0} bytes', de: '{0} Bytes', fr: '{0} octets', es: '{0} bytes' },
    'tip-delta-reading': { en: 'Reading the previous scan…', nl: 'Eerdere scan lezen…', de: 'Früheren Scan lesen…', fr: 'Lecture de l’analyse antérieure…', es: 'Leyendo el análisis anterior…' },
    'tip-own-scope': { en: 'Space in this folder, grouped by owner', nl: 'Ruimte in deze map, gegroepeerd per eigenaar', de: 'Speicher in diesem Ordner, nach Besitzer gruppiert', fr: 'Espace dans ce dossier, groupé par propriétaire', es: 'Espacio en esta carpeta, agrupado por propietario' },
    'tip-own-unresolved': { en: 'Owner could not be resolved: an unmapped SID, a denied ACL, or a volume without security data', nl: 'Eigenaar kon niet worden bepaald: een niet-toegewezen SID, een geweigerde ACL of een volume zonder beveiligingsgegevens', de: 'Besitzer konnte nicht ermittelt werden: eine nicht zugeordnete SID, ein verweigerter ACL oder ein Volume ohne Sicherheitsdaten', fr: 'Propriétaire non résolu : SID non mappé, ACL refusée ou volume sans données de sécurité', es: 'No se pudo resolver el propietario: SID sin asignar, ACL denegada o volumen sin datos de seguridad' },
    'tip-roots-row': { en: 'Each row is one scanned root; click a row to open it', nl: 'Elke rij is één gescande root; klik op een rij om die te openen', de: 'Jede Zeile ist ein gescannter Stamm; klicken Sie auf eine Zeile, um sie zu öffnen', fr: 'Chaque ligne est une racine analysée ; cliquez sur une ligne pour l’ouvrir', es: 'Cada fila es una raíz analizada; haz clic en una fila para abrirla' },
    'tip-search-clear': { en: 'Remove every remembered query — pinned searches stay', nl: 'Alle onthouden zoekopdrachten verwijderen — vastgezette blijven', de: 'Alle gemerkten Suchanfragen entfernen — angeheftete bleiben', fr: 'Supprimer toutes les recherches mémorisées — les épinglées restent', es: 'Eliminar todas las búsquedas recordadas — las fijadas permanecen' },
    'tip-search-pin': { en: '{0} this search (P when the row is focused)', nl: '{0} deze zoekopdracht (P wanneer de rij focus heeft)', de: '{0} diese Suche (P, wenn die Zeile fokussiert ist)', fr: '{0} cette recherche (P lorsque la ligne est sélectionnée)', es: '{0} esta búsqueda (P cuando la fila tiene el foco)' },
    'tip-search-row': { en: '{0} — Enter runs this search, P pins or unpins it', nl: '{0} — Enter voert deze zoekopdracht uit, P vastzetten of losmaken', de: '{0} — Eingabetaste führt diese Suche aus, P heftet sie an oder löst sie', fr: '{0} — Entrée lance cette recherche, P l’épingle ou la détache', es: '{0} — Intro ejecuta esta búsqueda, P la fija o la desfija' },
    'word-pin': { en: 'Pin', nl: 'Vastzetten', de: 'Anheften', fr: 'Épingler', es: 'Fijar' },
    'word-unpin': { en: 'Unpin', nl: 'Losmaken', de: 'Lösen', fr: 'Détacher', es: 'Desfijar' },
    'word-on': { en: 'on', nl: 'aan', de: 'an', fr: 'activé', es: 'activado' },
    'word-off': { en: 'off', nl: 'uit', de: 'aus', fr: 'désactivé', es: 'desactivado' },
    'tip-chip-scan': { en: 'One click — scan {0}', nl: 'Eén klik — scan {0}', de: 'Ein Klick — {0} scannen', fr: 'Un clic — analyser {0}', es: 'Un clic — analizar {0}' },
    'tip-delta-needs-scan': { en: 'The size-change view needs a finished scan before it can look for an earlier one', nl: 'De groottewijzigingsweergave heeft een voltooide scan nodig voordat hij een eerdere kan zoeken', de: 'Die Größenänderungsansicht benötigt einen abgeschlossenen Scan, bevor sie nach einem früheren suchen kann', fr: 'La vue des changements de taille nécessite une analyse terminée avant de chercher une précédente', es: 'La vista de cambio de tamaño necesita un análisis terminado antes de buscar uno anterior' },
    'tip-delta-asking': { en: 'Asking /history and the scan list for a reference point', nl: 'Vraagt /history en de scanlijst om een referentiepunt', de: 'Fragt /history und die Scanliste nach einem Referenzpunkt', fr: 'Interroge /history et la liste des analyses pour un point de référence', es: 'Consulta /history y la lista de análisis para obtener una referencia' },
    'tip-delta-scan': { en: 'Size column shows the change since the previous scan of this folder ({0}), which is still in memory. Green = shrank, red = grew, a dash = outside the compared sample.', nl: 'De kolom Grootte toont de wijziging sinds de vorige scan van deze map ({0}), die nog in het geheugen staat. Groen = kleiner, rood = groter, streepje = buiten de vergeleken selectie.', de: 'Die Spalte Größe zeigt die Änderung seit dem vorherigen Scan dieses Ordners ({0}), der noch im Speicher liegt. Grün = kleiner, rot = größer, Strich = außerhalb der verglichenen Auswahl.', fr: 'La colonne Taille montre le changement depuis l’analyse précédente de ce dossier ({0}), encore en mémoire. Vert = réduction, rouge = croissance, tiret = hors de l’échantillon comparé.', es: 'La columna Tamaño muestra el cambio desde el análisis anterior de esta carpeta ({0}), que sigue en memoria. Verde = se redujo, rojo = creció, guion = fuera de la muestra comparada.' },
    'tip-delta-history': { en: 'History has a previous record for this folder ({0}): {1} → {2}. History stores folder totals only, so the Size column cannot show a value per row. Scan this folder again to get per-row changes.', nl: 'De geschiedenis heeft een eerder record voor deze map ({0}): {1} → {2}. De geschiedenis bewaart alleen maptotalen, dus de kolom Grootte kan geen waarde per rij tonen. Scan deze map opnieuw voor wijzigingen per rij.', de: 'Der Verlauf hat einen früheren Eintrag für diesen Ordner ({0}): {1} → {2}. Der Verlauf speichert nur Ordnersummen, daher kann die Spalte Größe keinen Wert pro Zeile anzeigen. Scannen Sie diesen Ordner erneut für Änderungen pro Zeile.', fr: 'L’historique contient un enregistrement antérieur pour ce dossier ({0}) : {1} → {2}. L’historique ne stocke que les totaux des dossiers, la colonne Taille ne peut donc pas afficher de valeur par ligne. Relancez l’analyse de ce dossier pour obtenir les changements par ligne.', es: 'El historial tiene un registro anterior de esta carpeta ({0}): {1} → {2}. El historial solo guarda totales de carpetas, así que la columna Tamaño no puede mostrar un valor por fila. Vuelve a analizar esta carpeta para obtener cambios por fila.' },
    'tip-delta-none': { en: 'No earlier finished scan of this folder in memory, and no history record for it. Scan the folder again (or run `volundex scan` on it) and switch Δ Size back on to see growth and shrinkage.', nl: 'Geen eerdere voltooide scan van deze map in het geheugen en geen geschiedenisrecord ervoor. Scan de map opnieuw (of voer `volundex scan` erop uit) en zet Δ Grootte weer aan om groei en krimp te zien.', de: 'Kein früherer abgeschlossener Scan dieses Ordners im Speicher und kein Verlaufseintrag dafür. Scannen Sie den Ordner erneut (oder führen Sie `volundex scan` darauf aus) und schalten Sie Δ Größe wieder ein, um Wachstum und Schrumpfung zu sehen.', fr: 'Aucune analyse terminée antérieure de ce dossier en mémoire et aucun enregistrement d’historique. Relancez l’analyse du dossier (ou exécutez `volundex scan` dessus) et réactivez Δ Taille pour voir la croissance et la réduction.', es: 'No hay un análisis terminado anterior de esta carpeta en memoria ni un registro de historial. Vuelve a analizar la carpeta (o ejecuta `volundex scan` en ella) y activa de nuevo Δ Tamaño para ver el crecimiento y la reducción.' },
    'dock-title-extensions': { en: 'Extensions by total size', nl: 'Extensies op totale grootte', de: 'Erweiterungen nach Gesamtgröße', fr: 'Extensions par taille totale', es: 'Extensiones por tamaño total' },
    'dock-title-groups': { en: 'File-type groups — seven editable buckets, each row a filter', nl: 'Bestandstypegroepen — zeven bewerkbare buckets, elke rij een filter', de: 'Dateitypgruppen — sieben bearbeitbare Gruppen, jede Zeile ein Filter', fr: 'Groupes de types de fichiers — sept catégories modifiables, chaque ligne un filtre', es: 'Grupos de tipos de archivo — siete categorías editables, cada fila un filtro' },
    'dock-title-owners': { en: 'Space grouped by the owner of each item in this folder', nl: 'Ruimte gegroepeerd per eigenaar van elk item in deze map', de: 'Speicher nach Besitzer jedes Elements in diesem Ordner gruppiert', fr: 'Espace groupé par propriétaire de chaque élément de ce dossier', es: 'Espacio agrupado por el propietario de cada elemento de esta carpeta' },
    'dock-title-ages': { en: 'Files grouped by last-write age, on editable cut points', nl: 'Bestanden gegroepeerd op leeftijd sinds laatste wijziging, met bewerkbare grenzen', de: 'Dateien nach Alter seit der letzten Änderung, mit bearbeitbaren Grenzwerten', fr: 'Fichiers groupés par âge de dernière écriture, avec seuils modifiables', es: 'Archivos agrupados por antigüedad de última escritura, con cortes editables' },
    'dock-title-top': { en: 'The largest individual files', nl: 'De grootste afzonderlijke bestanden', de: 'Die größten einzelnen Dateien', fr: 'Les plus gros fichiers individuels', es: 'Los archivos individuales más grandes' },
    'dock-title-dupes': { en: 'Duplicate groups, hashed on demand', nl: 'Dubbele groepen, gehasht op aanvraag', de: 'Duplikatgruppen, bei Bedarf gehasht', fr: 'Groupes de doublons, hachés à la demande', es: 'Grupos duplicados, con hash a petición' },
    'dock-title-diff': { en: 'Compare two snapshots of the same folder', nl: 'Twee snapshots van dezelfde map vergelijken', de: 'Zwei Snapshots desselben Ordners vergleichen', fr: 'Comparer deux instantanés du même dossier', es: 'Comparar dos instantáneas de la misma carpeta' },
    'tab-history': { en: 'History', nl: 'Geschiedenis', de: 'Verlauf', fr: 'Historique', es: 'Historial' },
    'dock-title-history': { en: 'History — scan history and saved schedules', nl: 'Geschiedenis — scanhistorie en opgeslagen planningen', de: 'Verlauf — Scan-Verlauf und gespeicherte Zeitpläne', fr: 'Historique — historique des analyses et planifications enregistrées', es: 'Historial — historial de análisis y programaciones guardadas' },
    'hs-schedules-title': { en: 'Schedules', nl: 'Planningen', de: 'Zeitpläne', fr: 'Planifications', es: 'Programaciones' },
    'hs-history-title': { en: 'History', nl: 'Geschiedenis', de: 'Verlauf', fr: 'Historique', es: 'Historial' },
    'hs-schedules-note': { en: 'Edit schedules from the CLI: volundex schedule …', nl: 'Planningen beheren via de CLI: volundex schedule …', de: 'Zeitpläne über die CLI bearbeiten: volundex schedule …', fr: 'Modifier les planifications depuis la CLI : volundex schedule …', es: 'Edita las programaciones desde la CLI: volundex schedule …' },
    'hs-refresh': { en: 'Refresh', nl: 'Verversen', de: 'Aktualisieren', fr: 'Actualiser', es: 'Actualizar' },
    'hs-refresh-title': { en: 'Reload scan history and saved schedules', nl: 'Scanhistorie en opgeslagen planningen opnieuw laden', de: 'Scan-Verlauf und gespeicherte Zeitpläne neu laden', fr: 'Recharger l’historique des analyses et les planifications enregistrées', es: 'Volver a cargar el historial de análisis y las programaciones guardadas' },
    'hs-th-name': { en: 'Name', nl: 'Naam', de: 'Name', fr: 'Nom', es: 'Nombre' },
    'hs-th-cadence': { en: 'Cadence', nl: 'Frequentie', de: 'Intervall', fr: 'Fréquence', es: 'Frecuencia' },
    'hs-th-time': { en: 'Time', nl: 'Tijd', de: 'Zeit', fr: 'Heure', es: 'Hora' },
    'hs-loading': { en: 'Loading…', nl: 'Laden…', de: 'Laden…', fr: 'Chargement…', es: 'Cargando…' },
    'hs-schedules-empty': { en: 'No schedules yet — create one with `volundex schedule`', nl: 'Nog geen planningen — maak er een met `volundex schedule`', de: 'Noch keine Zeitpläne — erstelle einen mit `volundex schedule`', fr: 'Aucune planification — créez-en une avec `volundex schedule`', es: 'Aún no hay programaciones — crea una con `volundex schedule`' },
    'hs-history-empty': { en: 'No history yet — run a scan', nl: 'Nog geen geschiedenis — voer een scan uit', de: 'Noch kein Verlauf — führe einen Scan aus', fr: 'Aucun historique — lancez une analyse', es: 'Aún no hay historial — ejecuta un análisis' },
    'hs-schedules-error': { en: 'Could not load schedules — {0}', nl: 'Kan planningen niet laden — {0}', de: 'Zeitpläne konnten nicht geladen werden — {0}', fr: 'Impossible de charger les planifications — {0}', es: 'No se pudieron cargar las programaciones — {0}' },
    'hs-history-error': { en: 'Could not load history — {0}', nl: 'Kan geschiedenis niet laden — {0}', de: 'Verlauf konnte nicht geladen werden — {0}', fr: 'Impossible de charger l’historique — {0}', es: 'No se pudo cargar el historial — {0}' },
    'hs-cadence-every': { en: 'every {0} min', nl: 'elke {0} min', de: 'alle {0} Min.', fr: 'toutes les {0} min', es: 'cada {0} min' },
    'hs-cadence-weekly': { en: 'weekly on {0} at {1}', nl: 'wekelijks op {0} om {1}', de: 'wöchentlich am {0} um {1}', fr: 'chaque semaine le {0} à {1}', es: 'semanal los {0} a las {1}' },
    'hs-cadence-daily': { en: 'daily at {0}', nl: 'dagelijks om {0}', de: 'täglich um {0}', fr: 'chaque jour à {0}', es: 'diario a las {0}' },
    'density-title': { en: 'Row density — switch between comfortable and compact', nl: 'Rijhoogte — schakelen tussen comfortabel en compact', de: 'Zeilendichte — zwischen Komfortabel und Kompakt wechseln', fr: 'Densité des lignes — basculer entre confortable et compact', es: 'Densidad de filas — alternar entre cómoda y compacta' },
    'density-tip-comfortable': { en: 'Row density: comfortable ({0} px rows) — switch to compact', nl: 'Rijhoogte: comfortabel ({0} px rijen) — schakelen naar compact', de: 'Zeilendichte: komfortabel ({0} px Zeilen) — auf kompakt umschalten', fr: 'Densité des lignes : confortable ({0} px par ligne) — passer à compact', es: 'Densidad de filas: cómoda ({0} px por fila) — cambiar a compacta' },
    'density-tip-compact': { en: 'Row density: compact ({0} px rows) — switch to comfortable', nl: 'Rijhoogte: compact ({0} px rijen) — schakelen naar comfortabel', de: 'Zeilendichte: kompakt ({0} px Zeilen) — auf komfortabel umschalten', fr: 'Densité des lignes : compact ({0} px par ligne) — passer à confortable', es: 'Densidad de filas: compacta ({0} px por fila) — cambiar a cómoda' },
    'theme-title': { en: 'Theme — switch between system, dark and light', nl: 'Thema — schakelen tussen systeem, donker en licht', de: 'Farbschema — zwischen System, Dunkel und Hell wechseln', fr: 'Thème — basculer entre système, sombre et clair', es: 'Tema — alternar entre sistema, oscuro y claro' },
    'theme-tip-auto': { en: 'Theme: follow the system — click for dark', nl: 'Thema: volgt het systeem — klik voor donker', de: 'Farbschema: folgt dem System — klicken für Dunkel', fr: 'Thème : suit le système — cliquer pour sombre', es: 'Tema: sigue el sistema — clic para oscuro' },
    'theme-tip-dark': { en: 'Theme: dark — click for light', nl: 'Thema: donker — klik voor licht', de: 'Farbschema: dunkel — klicken für Hell', fr: 'Thème : sombre — cliquer pour clair', es: 'Tema: oscuro — clic para claro' },
    'theme-tip-light': { en: 'Theme: light — click for auto', nl: 'Thema: licht — klik voor auto', de: 'Farbschema: hell — klicken für Auto', fr: 'Thème : clair — cliquer pour auto', es: 'Tema: claro — clic para automático' },
    'size-input-title': { en: 'Accepts 10M, 1.5 G or 1,5 G', nl: 'Accepteert 10M, 1.5 G of 1,5 G', de: 'Akzeptiert 10M, 1.5 G oder 1,5 G', fr: 'Accepte 10M, 1.5 G ou 1,5 G', es: 'Acepta 10M, 1.5 G o 1,5 G' },
    'find-q-title': { en: 'Search the whole scan by name; * and ? are wildcards. Press / to focus this field (can be turned off in Help). Down arrow or the History button shows pinned and past searches', nl: 'Doorzoekt de hele scan op naam; * en ? zijn jokertekens. Druk op / om dit veld te focussen (uit te schakelen in Help). Pijltje omlaag of de knop Geschiedenis toont vastgezette en eerdere zoekopdrachten', de: 'Durchsucht den gesamten Scan nach Namen; * und ? sind Platzhalter. / drücken, um dieses Feld zu fokussieren (in Hilfe abschaltbar). Pfeil unten oder die Schaltfläche Verlauf zeigt angeheftete und frühere Suchen', fr: 'Recherche par nom dans toute l’analyse ; * et ? sont des jokers. Appuyez sur / pour cibler ce champ (désactivable dans Aide). Flèche bas ou le bouton Historique affiche les recherches épinglées et passées', es: 'Busca por nombre en todo el análisis; * y ? son comodines. Pulse / para enfocar este campo (se puede desactivar en Ayuda). Flecha abajo o el botón Historial muestra búsquedas fijadas y anteriores' },
    'find-min-title': { en: 'Minimum size — accepts 10M, 1.5 G or 1,5 G', nl: 'Minimale grootte — accepteert 10M, 1.5 G of 1,5 G', de: 'Mindestgröße — akzeptiert 10M, 1.5 G oder 1,5 G', fr: 'Taille minimale — accepte 10M, 1.5 G ou 1,5 G', es: 'Tamaño mínimo — acepta 10M, 1.5 G o 1,5 G' },
    'reset-view-title': { en: 'Put the panes, dock and table columns back to their default sizes', nl: 'Zet de panelen, dock en tabelkolommen terug naar hun standaardformaat', de: 'Setzt Bereiche, Dock und Tabellenspalten auf ihre Standardgrößen zurück', fr: 'Rétablit les tailles par défaut des panneaux, du dock et des colonnes', es: 'Restaura los tamaños predeterminados de paneles, dock y columnas' },
    'st-scope-title': { en: 'Scan target', nl: 'Scandoel', de: 'Scan-Ziel', fr: 'Cible de l’analyse', es: 'Destino del análisis' },
    'export-title-generic': { en: 'Download the whole scan', nl: 'De hele scan downloaden', de: 'Den gesamten Scan herunterladen', fr: 'Télécharger toute l’analyse', es: 'Descargar todo el análisis' },
    'export-aria-generic': { en: 'Export the whole scan', nl: 'De hele scan exporteren', de: 'Den gesamten Scan exportieren', fr: 'Exporter toute l’analyse', es: 'Exportar todo el análisis' },
    'hl-note-initial': { en: 'Display only — no row is hidden.', nl: 'Alleen weergave — er wordt geen rij verborgen.', de: 'Nur Anzeige — keine Zeile wird ausgeblendet.', fr: 'Affichage uniquement — aucune ligne n’est masquée.', es: 'Solo visualización: no se oculta ninguna fila.' },
    'shortcuts-toggle': { en: 'Enable / to focus search', nl: 'Schakel / in om het zoekveld te focussen', de: '/ aktivieren, um die Suche zu fokussieren', fr: 'Activer / pour cibler la recherche', es: 'Activar / para enfocar la búsqueda' },
    'copy-tip-rows': { en: 'Copy {0} {0|row|rows} as TSV (path, size, allocated, files, folders, modified) — Ctrl+C copies the selected row', nl: '{0} {0|rij|rijen} kopiëren als TSV (pad, grootte, toegewezen, bestanden, mappen, gewijzigd) — Ctrl+C kopieert de geselecteerde rij', de: '{0} {0|Zeile|Zeilen} als TSV kopieren (Pfad, Größe, belegt, Dateien, Ordner, geändert) — Strg+C kopiert die ausgewählte Zeile', fr: 'Copier {0} {0|ligne|lignes} en TSV (chemin, taille, alloué, fichiers, dossiers, modifié) — Ctrl+C copie la ligne sélectionnée', es: 'Copiar {0} {0|fila|filas} como TSV (ruta, tamaño, asignado, archivos, carpetas, modificado) — Ctrl+C copia la fila seleccionada' },
    'copy-tip-nothing': { en: 'Nothing to copy yet', nl: 'Nog niets te kopiëren', de: 'Noch nichts zu kopieren', fr: 'Rien à copier pour l’instant', es: 'Nada que copiar todavía' },
    'copy-path-done': { en: 'Copied path to clipboard', nl: 'Pad naar klembord gekopieerd', de: 'Pfad in die Zwischenablage kopiert', fr: 'Chemin copié dans le presse-papiers', es: 'Ruta copiada al portapapeles' },
    'err-timeout': { en: 'request timed out — is `volundex serve` still running?', nl: 'verzoek verlopen — draait `volundex serve` nog?', de: 'Zeitüberschreitung — läuft `volundex serve` noch?', fr: 'délai dépassé — `volundex serve` est-il encore lancé ?', es: 'tiempo agotado: ¿sigue en ejecución `volundex serve`?' },
    'err-unreachable': { en: 'cannot reach the local service — start it with `volundex serve`', nl: 'kan de lokale service niet bereiken — start deze met `volundex serve`', de: 'lokaler Dienst nicht erreichbar — mit `volundex serve` starten', fr: 'service local injoignable — démarrez-le avec `volundex serve`', es: 'no se puede contactar con el servicio local: inícielo con `volundex serve`' },
    'banner-token-401': { en: 'You are not signed in. A sign-in link works once and only for ten minutes. Enter the access token below, or start Volundex again.', nl: 'U bent niet aangemeld. Een aanmeldlink werkt één keer en maar tien minuten. Voer hieronder het toegangstoken in, of start Volundex opnieuw.', de: 'Sie sind nicht angemeldet. Ein Anmeldelink funktioniert einmal und nur zehn Minuten lang. Geben Sie unten das Zugriffstoken ein oder starten Sie Volundex neu.', fr: 'Vous n’êtes pas connecté. Un lien de connexion fonctionne une seule fois, pendant dix minutes. Saisissez le jeton d’accès ci-dessous ou redémarrez Volundex.', es: 'No ha iniciado sesión. Un enlace de acceso funciona una sola vez y durante diez minutos. Introduzca abajo el token de acceso o vuelva a iniciar Volundex.' },
    'tip-token-copy': { en: 'The terminal where you started `volundex serve` shows the access token.', nl: 'De terminal waarin u `volundex serve` startte, toont het toegangstoken.', de: 'Das Terminal, in dem Sie `volundex serve` gestartet haben, zeigt das Zugriffstoken.', fr: 'Le terminal où vous avez lancé `volundex serve` affiche le jeton d’accès.', es: 'La terminal donde inició `volundex serve` muestra el token de acceso.' },
    'tip-token-fresh': { en: 'Every start makes a new token, unless you chose your own.', nl: 'Elke start maakt een nieuw token, tenzij u zelf een token koos.', de: 'Jeder Start erzeugt ein neues Token, außer Sie haben selbst eines gewählt.', fr: 'Chaque démarrage crée un nouveau jeton, sauf si vous avez choisi le vôtre.', es: 'Cada inicio crea un token nuevo, salvo que haya elegido el suyo.' },
    'signin-label': { en: 'Access token', nl: 'Toegangstoken', de: 'Zugriffstoken', fr: 'Jeton d’accès', es: 'Token de acceso' },
    'signin-button': { en: 'Sign in', nl: 'Aanmelden', de: 'Anmelden', fr: 'Se connecter', es: 'Iniciar sesión' },
    'signin-wrong': { en: 'That token is not right. Check it and try again.', nl: 'Dat token klopt niet. Controleer het en probeer het opnieuw.', de: 'Dieses Token stimmt nicht. Prüfen Sie es und versuchen Sie es erneut.', fr: 'Ce jeton n’est pas correct. Vérifiez-le et réessayez.', es: 'Ese token no es correcto. Compruébelo e inténtelo de nuevo.' },
    'banner-unreachable': { en: 'Cannot reach the Volundex service: {0}', nl: 'Kan de Volundex-service niet bereiken: {0}', de: 'Volundex-Dienst nicht erreichbar: {0}', fr: 'Service Volundex injoignable : {0}', es: 'No se puede contactar con el servicio Volundex: {0}' },
    'tip-start-serve': { en: 'Start the service with `volundex serve` from a terminal.', nl: 'Start de service met `volundex serve` vanuit een terminal.', de: 'Den Dienst mit `volundex serve` in einem Terminal starten.', fr: 'Démarrez le service avec `volundex serve` dans un terminal.', es: 'Inicie el servicio con `volundex serve` desde una terminal.' },
    'tip-loopback-only': { en: 'The UI talks only to 127.0.0.1 on the origin that served it.', nl: 'De interface praat alleen met 127.0.0.1 op de oorsprong die deze heeft geserveerd.', de: 'Die Oberfläche spricht nur mit 127.0.0.1 auf dem Ursprung, der sie ausgeliefert hat.', fr: 'L’interface ne parle qu’à 127.0.0.1 sur l’origine qui l’a servie.', es: 'La interfaz solo habla con 127.0.0.1 en el origen que la sirvió.' },
    'scan-cancelled': { en: 'Scan cancelled.', nl: 'Scan geannuleerd.', de: 'Scan abgebrochen.', fr: 'Analyse annulée.', es: 'Análisis cancelado.' },
    'scan-failed': { en: 'Scan failed.', nl: 'Scan mislukt.', de: 'Scan fehlgeschlagen.', fr: 'Analyse échouée.', es: 'El análisis ha fallado.' },
    'scan-open-failed': { en: 'Could not open that scan: {0}', nl: 'Kon die scan niet openen: {0}', de: 'Dieser Scan konnte nicht geöffnet werden: {0}', fr: 'Impossible d’ouvrir cette analyse : {0}', es: 'No se pudo abrir ese análisis: {0}' },
    'load-root-failed-title': { en: 'The scan finished, but its root folder could not be read', nl: 'De scan is voltooid, maar de hoofdmap kon niet worden gelezen', de: 'Der Scan ist abgeschlossen, aber der Stammordner konnte nicht gelesen werden', fr: 'L’analyse est terminée, mais son dossier racine n’a pas pu être lu', es: 'El análisis terminó, pero no se pudo leer su carpeta raíz' },
    'load-root-failed-body': { en: 'The job is in memory; reloading the page retries the read.', nl: 'De taak staat in het geheugen; de pagina herladen leest opnieuw.', de: 'Der Job liegt im Speicher; das Neuladen der Seite versucht das Lesen erneut.', fr: 'La tâche est en mémoire ; recharger la page relance la lecture.', es: 'El trabajo está en memoria; recargar la página reintenta la lectura.' },
    'scan-gone-banner': { en: 'That scan is no longer in memory — it was cancelled or the service restarted. Start a new scan, or pick another one from the Scans list.', nl: 'Die scan staat niet meer in het geheugen — deze is geannuleerd of de service is opnieuw gestart. Start een nieuwe scan of kies een andere uit de lijst Scans.', de: 'Dieser Scan ist nicht mehr im Speicher — er wurde abgebrochen oder der Dienst wurde neu gestartet. Einen neuen Scan starten oder einen anderen aus der Liste Scans wählen.', fr: 'Cette analyse n’est plus en mémoire — elle a été annulée ou le service a redémarré. Lancez une nouvelle analyse ou choisissez-en une autre dans la liste Analyses.', es: 'Ese análisis ya no está en memoria: se canceló o el servicio se reinició. Inicie un análisis nuevo o elija otro en la lista Análisis.' },
    'scan-gone-empty': { en: 'Scan no longer in memory', nl: 'Scan niet meer in het geheugen', de: 'Scan nicht mehr im Speicher', fr: 'Analyse plus en mémoire', es: 'Análisis ya no en memoria' },
    'scan-start-failed': { en: 'Could not start the scan: {0}', nl: 'Kon de scan niet starten: {0}', de: 'Der Scan konnte nicht gestartet werden: {0}', fr: 'Impossible de lancer l’analyse : {0}', es: 'No se pudo iniciar el análisis: {0}' },
    'status-scan-complete': { en: 'Scan complete: {0} {0|file|files} in {1} {1|folder|folders}, {2}{3}.', nl: 'Scan voltooid: {0} {0|bestand|bestanden} in {1} {1|map|mappen}, {2}{3}.', de: 'Scan abgeschlossen: {0} {0|Datei|Dateien} in {1} {1|Ordner|Ordnern}, {2}{3}.', fr: 'Analyse terminée : {0} {0|fichier|fichiers} dans {1} {1|dossier|dossiers}, {2}{3}.', es: 'Análisis completado: {0} {0|archivo|archivos} en {1} {1|carpeta|carpetas}, {2}{3}.' },
    'status-errors-suffix': { en: ', {0} {0|error|errors}', nl: ', {0} {0|fout|fouten}', de: ', {0} Fehler', fr: ', {0} {0|erreur|erreurs}', es: ', {0} {0|error|errores}' },
    'status-scanning': { en: 'Scanning {0}: {1} files, {2} folders, {3}.', nl: 'Scannen van {0}: {1} bestanden, {2} mappen, {3}.', de: 'Scanne {0}: {1} Dateien, {2} Ordner, {3}.', fr: 'Analyse de {0} : {1} fichiers, {2} dossiers, {3}.', es: 'Analizando {0}: {1} archivos, {2} carpetas, {3}.' },
    'announce-scanning': { en: 'Scanning {0}: {1} entries{2}, {3}.', nl: 'Scannen van {0}: {1} items{2}, {3}.', de: 'Scanne {0}: {1} Einträge{2}, {3}.', fr: 'Analyse de {0} : {1} entrées{2}, {3}.', es: 'Analizando {0}: {1} entradas{2}, {3}.' },
    'announce-percent': { en: ', {0} percent', nl: ', {0} procent', de: ', {0} Prozent', fr: ', {0} pour cent', es: ', {0} por ciento' },
    'announce-percent-est': { en: ', {0} percent estimated', nl: ', {0} procent geschat', de: ', {0} Prozent geschätzt', fr: ', {0} pour cent estimé', es: ', {0} por ciento estimado' },
    'st-rate-avg': { en: '{0} avg', nl: '{0} gem.', de: '{0} Ø', fr: '{0} moy.', es: '{0} prom.' },
    'progress-valuetext': { en: '{0} percent, {1} of {2} entries', nl: '{0} procent, {1} van {2} items', de: '{0} Prozent, {1} von {2} Einträgen', fr: '{0} pour cent, {1} sur {2} entrées', es: '{0} por ciento, {1} de {2} entradas' },
    'progress-valuetext-est': { en: '{0} percent, {1} of about {2} entries', nl: '{0} procent, {1} van ongeveer {2} items', de: '{0} Prozent, {1} von etwa {2} Einträgen', fr: '{0} pour cent, {1} sur environ {2} entrées', es: '{0} por ciento, {1} de unas {2} entradas' },
    'progress-scanning-est': { en: 'Scanning {0} · {1}% (est.) · {2} / {3} entries · {4} · {5} files/s · {6}', nl: 'Scannen van {0} · {1}% (schatting) · {2} / {3} items · {4} · {5} bestanden/s · {6}', de: 'Scanne {0} · {1}% (geschätzt) · {2} / {3} Einträge · {4} · {5} Dateien/s · {6}', fr: 'Analyse de {0} · {1}% (estimé) · {2} / {3} entrées · {4} · {5} fichiers/s · {6}', es: 'Analizando {0} · {1}% (est.) · {2} / {3} entradas · {4} · {5} archivos/s · {6}' },
    'progress-scanning': { en: 'Scanning {0} · {1} entries · {2} · {3} files/s · {4}{5}', nl: 'Scannen van {0} · {1} items · {2} · {3} bestanden/s · {4}{5}', de: 'Scanne {0} · {1} Einträge · {2} · {3} Dateien/s · {4}{5}', fr: 'Analyse de {0} · {1} entrées · {2} · {3} fichiers/s · {4}{5}', es: 'Analizando {0} · {1} entradas · {2} · {3} archivos/s · {4}{5}' },
    'progress-errors': { en: ' · {0} {0|error|errors}', nl: ' · {0} {0|fout|fouten}', de: ' · {0} Fehler', fr: ' · {0} {0|erreur|erreurs}', es: ' · {0} {0|error|errores}' },
    'progress-est-title': { en: 'The percentage is estimated from the last finished scan of this folder; the entry count is live.', nl: 'Het percentage is geschat op basis van de laatst voltooide scan van deze map; het aantal items is actueel.', de: 'Der Prozentsatz wird aus dem zuletzt abgeschlossenen Scan dieses Ordners geschätzt; die Eintragszahl ist live.', fr: 'Le pourcentage est estimé à partir de la dernière analyse terminée de ce dossier ; le nombre d’entrées est en direct.', es: 'El porcentaje se estima a partir del último análisis completado de esta carpeta; el recuento de entradas es en vivo.' },
    'load-valuetext': { en: 'Building the view: step {0} of {1}', nl: 'Weergave opbouwen: stap {0} van {1}', de: 'Ansicht wird aufgebaut: Schritt {0} von {1}', fr: 'Construction de la vue : étape {0} sur {1}', es: 'Construyendo la vista: paso {0} de {1}' },
    'load-step-tree': { en: 'reading the folder tree', nl: 'mappenboom lezen', de: 'Ordnerbaum lesen', fr: 'lecture de l’arbre des dossiers', es: 'leyendo el árbol de carpetas' },
    'load-step-map': { en: 'laying out the treemap', nl: 'treemap indelen', de: 'Treemap anordnen', fr: 'disposition du treemap', es: 'distribuyendo el treemap' },
    'load-step-analysis': { en: 'reading the analysis', nl: 'analyse lezen', de: 'Analyse lesen', fr: 'lecture de l’analyse', es: 'leyendo el análisis' },
    'load-progress': { en: 'Building the view · {0} of {1} · {2}', nl: 'Weergave opbouwen · {0} van {1} · {2}', de: 'Ansicht wird aufgebaut · {0} von {1} · {2}', fr: 'Construction de la vue · {0} sur {1} · {2}', es: 'Construyendo la vista · {0} de {1} · {2}' },
    'tree-count-rows': { en: '{0} {0|row|rows}', nl: '{0} {0|rij|rijen}', de: '{0} {0|Zeile|Zeilen}', fr: '{0} {0|ligne|lignes}', es: '{0} {0|fila|filas}' },
    'tree-count-title': { en: '{0} {0|visible folder row|visible folder rows}; branches load as you expand them', nl: '{0} {0|zichtbare maprij|zichtbare maprijen}; takken laden terwijl u ze uitvouwt', de: '{0} {0|sichtbare Ordnerzeile|sichtbare Ordnerzeilen}; Zweige laden beim Aufklappen', fr: '{0} {0|ligne de dossier visible|lignes de dossiers visibles} ; les branches se chargent à l’ouverture', es: '{0} {0|fila de carpeta visible|filas de carpetas visibles}; las ramas se cargan al expandirlas' },
    'tree-foot-keys': { en: '{0} — keyboard: ↑↓ move · → expand · ← collapse · Enter open', nl: '{0} — toetsenbord: ↑↓ verplaatsen · → uitvouwen · ← samenvouwen · Enter openen', de: '{0} — Tastatur: ↑↓ bewegen · → aufklappen · ← zuklappen · Eingabe öffnen', fr: '{0} — clavier : ↑↓ déplacer · → développer · ← réduire · Entrée ouvrir', es: '{0} — teclado: ↑↓ mover · → expandir · ← contraer · Intro abrir' },
    'flag-directory': { en: 'Directory', nl: 'Map', de: 'Verzeichnis', fr: 'Répertoire', es: 'Directorio' },
    'flag-reparse': { en: 'Reparse point', nl: 'Reparsepunt', de: 'Reparse-Punkt', fr: 'Point de réanalyse', es: 'Punto de reanálisis' },
    'flag-hidden': { en: 'Hidden', nl: 'Verborgen', de: 'Versteckt', fr: 'Caché', es: 'Oculto' },
    'flag-system': { en: 'System', nl: 'Systeem', de: 'System', fr: 'Système', es: 'Sistema' },
    'flag-compressed': { en: 'Compressed', nl: 'Gecomprimeerd', de: 'Komprimiert', fr: 'Compressé', es: 'Comprimido' },
    'flag-sparse': { en: 'Sparse', nl: 'Sparse', de: 'Sparse', fr: 'Sparse', es: 'Disperso' },
    'flag-hardlink': { en: 'Hardlink', nl: 'Hardlink', de: 'Hardlink', fr: 'Lien physique', es: 'Enlace físico' },
    'flag-ntfs': { en: 'NTFS metafile', nl: 'NTFS-metabestand', de: 'NTFS-Metadatei', fr: 'Métadonnée NTFS', es: 'Metarchivo NTFS' },
    'ct-count-filtered': { en: '{0} of {1} shown', nl: '{0} van {1} getoond', de: '{0} von {1} angezeigt', fr: '{0} sur {1} affichés', es: '{0} de {1} mostrados' },
    'ct-count-partial': { en: '{0} / {1}', nl: '{0} / {1}', de: '{0} / {1}', fr: '{0} / {1}', es: '{0} / {1}' },
    'ct-count-items': { en: '{0} {0|item|items}', nl: '{0} {0|item|items}', de: '{0} {0|Eintrag|Einträge}', fr: '{0} {0|élément|éléments}', es: '{0} {0|elemento|elementos}' },
    'ct-count-title-folder': { en: '{0} in {1}', nl: '{0} in {1}', de: '{0} in {1}', fr: '{0} dans {1}', es: '{0} en {1}' },
    'ct-count-title-hidden': { en: '{0} — {1} rows hidden by the view filters', nl: '{0} — {1} rijen verborgen door de weergavefilters', de: '{0} — {1} Zeilen durch die Ansichtsfilter ausgeblendet', fr: '{0} — {1} lignes masquées par les filtres d’affichage', es: '{0} — {1} filas ocultas por los filtros de vista' },
    'ct-foot-folder-one': { en: '{0} folder', nl: '{0} map', de: '{0} Ordner', fr: '{0} dossier', es: '{0} carpeta' },
    'ct-foot-folder-many': { en: '{0} folders', nl: '{0} mappen', de: '{0} Ordner', fr: '{0} dossiers', es: '{0} carpetas' },
    'ct-foot-file-one': { en: '{0} file', nl: '{0} bestand', de: '{0} Datei', fr: '{0} fichier', es: '{0} archivo' },
    'ct-foot-file-many': { en: '{0} files', nl: '{0} bestanden', de: '{0} Dateien', fr: '{0} fichiers', es: '{0} archivos' },
    'ct-foot-est': { en: 'est. {0} at {1}/GB', nl: 'geschat {0} bij {1}/GB', de: 'geschätzt {0} bei {1}/GB', fr: 'estimé {0} à {1}/GB', es: 'est. {0} a {1}/GB' },
    'ct-foot-hidden': { en: '{0} hidden by filters', nl: '{0} verborgen door filters', de: '{0} durch Filter ausgeblendet', fr: '{0} masqués par les filtres', es: '{0} ocultos por filtros' },
    'ct-foot-dblclick': { en: 'double-click a folder to open it', nl: 'dubbelklik op een map om deze te openen', de: 'Ordner doppelklicken, um ihn zu öffnen', fr: 'double-cliquez un dossier pour l’ouvrir', es: 'doble clic en una carpeta para abrirla' },
    'ct-foot-loading': { en: 'loading…', nl: 'laden…', de: 'laden…', fr: 'chargement…', es: 'cargando…' },
    'ct-foot-more': { en: 'Load {0} more', nl: '{0} meer laden', de: '{0} weitere laden', fr: 'Charger {0} de plus', es: 'Cargar {0} más' },
    'ct-foot-more-not-loaded': { en: '{0} more not loaded', nl: '{0} meer niet geladen', de: '{0} weitere nicht geladen', fr: '{0} de plus non chargés', es: '{0} más sin cargar' },
    'ct-match-one': { en: '{0} match', nl: '{0} treffer', de: '{0} Treffer', fr: '{0} correspondance', es: '{0} coincidencia' },
    'ct-match-many': { en: '{0} matches', nl: '{0} treffers', de: '{0} Treffer', fr: '{0} correspondances', es: '{0} coincidencias' },
    'ct-count-title-scan': { en: '{0} across the whole scan', nl: '{0} in de hele scan', de: '{0} im gesamten Scan', fr: '{0} dans toute l’analyse', es: '{0} en todo el análisis' },
    'ct-foot-search': { en: 'Name search across the whole scan (API limit {0})', nl: 'Naamzoekopdracht in de hele scan (API-limiet {0})', de: 'Namensuche im gesamten Scan (API-Limit {0})', fr: 'Recherche par nom dans toute l’analyse (limite API {0})', es: 'Búsqueda por nombre en todo el análisis (límite API {0})' },
    'ct-foot-truncated': { en: 'truncated', nl: 'afgekapt', de: 'abgeschnitten', fr: 'tronqué', es: 'truncado' },
    'ct-file-one': { en: '{0} file', nl: '{0} bestand', de: '{0} Datei', fr: '{0} fichier', es: '{0} archivo' },
    'ct-file-many': { en: '{0} files', nl: '{0} bestanden', de: '{0} Dateien', fr: '{0} fichiers', es: '{0} archivos' },
    'ct-count-title-contents': { en: '{0} with matching contents', nl: '{0} met overeenkomende inhoud', de: '{0} mit passendem Inhalt', fr: '{0} avec un contenu correspondant', es: '{0} con contenido coincidente' },
    'ct-foot-grep': { en: 'Content search · {0} {0|file|files} scanned · {1}{2}', nl: 'Inhoudszoekopdracht · {0} {0|bestand|bestanden} gescand · {1}{2}', de: 'Inhaltssuche · {0} {0|Datei|Dateien} gescannt · {1}{2}', fr: 'Recherche de contenu · {0} {0|fichier analysé|fichiers analysés} · {1}{2}', es: 'Búsqueda de contenido · {0} {0|archivo analizado|archivos analizados} · {1}{2}' },
    'ct-foot-budget': { en: ' · read budget exhausted', nl: ' · leesbudget uitgeput', de: ' · Lesebudget erschöpft', fr: ' · budget de lecture épuisé', es: ' · presupuesto de lectura agotado' },
    'ct-nodes': { en: '{0} nodes', nl: '{0} knooppunten', de: '{0} Knoten', fr: '{0} nœuds', es: '{0} nodos' },
    'ct-count-title-below': { en: '{0} below {1}', nl: '{0} onder {1}', de: '{0} unter {1}', fr: '{0} sous {1}', es: '{0} bajo {1}' },
    'ct-foot-flat': { en: 'Descendants of {0} · largest 64 per folder · depth {1} · capped at {2} (API /tree limits)', nl: 'Onderliggende items van {0} · grootste 64 per map · diepte {1} · begrensd op {2} (API /tree-limieten)', de: 'Nachfahren von {0} · größte 64 pro Ordner · Tiefe {1} · begrenzt auf {2} (API-/tree-Limits)', fr: 'Descendants de {0} · 64 plus gros par dossier · profondeur {1} · plafonné à {2} (limites API /tree)', es: 'Descendientes de {0} · 64 mayores por carpeta · profundidad {1} · limitado a {2} (límites API /tree)' },
    'this-folder': { en: 'this folder', nl: 'deze map', de: 'dieser Ordner', fr: 'ce dossier', es: 'esta carpeta' },
    'the-folder': { en: 'the folder', nl: 'de map', de: 'der Ordner', fr: 'le dossier', es: 'la carpeta' },
    'searching-contents': { en: 'Searching file contents…', nl: 'Bestandsinhoud doorzoeken…', de: 'Dateiinhalte durchsuchen…', fr: 'Recherche dans le contenu des fichiers…', es: 'Buscando en el contenido de los archivos…' },
    'searching-names': { en: 'Searching names…', nl: 'Namen doorzoeken…', de: 'Namen durchsuchen…', fr: 'Recherche des noms…', es: 'Buscando nombres…' },
    'collecting-descendants': { en: 'Collecting descendants…', nl: 'Onderliggende items verzamelen…', de: 'Nachfahren sammeln…', fr: 'Collecte des descendants…', es: 'Recopilando descendientes…' },
    'descendants-failed': { en: 'Could not build the descendant view: {0}', nl: 'Kon de weergave van onderliggende items niet opbouwen: {0}', de: 'Die Nachfahren-Ansicht konnte nicht aufgebaut werden: {0}', fr: 'Impossible de construire la vue des descendants : {0}', es: 'No se pudo construir la vista de descendientes: {0}' },
    'tm-meta-title': { en: 'Treemap root: {0} · {1} measurable children · {2} top-level tiles{3}{4}{5} · total {6}', nl: 'Treemapwortel: {0} · {1} meetbare onderliggende items · {2} tegels op topniveau{3}{4}{5} · totaal {6}', de: 'Treemap-Wurzel: {0} · {1} messbare untergeordnete Elemente · {2} Kacheln oberster Ebene{3}{4}{5} · gesamt {6}', fr: 'Racine du treemap : {0} · {1} enfants mesurables · {2} tuiles de premier niveau{3}{4}{5} · total {6}', es: 'Raíz del treemap: {0} · {1} hijos medibles · {2} mosaicos de nivel superior{3}{4}{5} · total {6}' },
    'tm-meta-grouped': { en: ' · {0} {0|small item folded|small items folded} into a "smaller items" tile', nl: ' · {0} {0|klein item samengevoegd|kleine items samengevoegd} in een tegel "kleinere items"', de: ' · {0} {0|kleines Element in|kleine Elemente in} einer Kachel "kleinere Elemente" zusammengefasst', fr: ' · {0} {0|petit élément regroupé|petits éléments regroupés} dans une tuile « éléments plus petits »', es: ' · {0} {0|elemento pequeño agrupado|elementos pequeños agrupados} en un mosaico "elementos más pequeños"' },
    'tm-meta-sub': { en: ' · {0} {0|detail tile|detail tiles}', nl: ' · {0} {0|detailtegel|detailtegels}', de: ' · {0} {0|Detailkachel|Detailkacheln}', fr: ' · {0} {0|tuile de détail|tuiles de détail}', es: ' · {0} {0|mosaico de detalle|mosaicos de detalle}' },
    'tm-meta-subgrouped': { en: ' · {0} {0|detail item grouped|detail items grouped}', nl: ' · {0} {0|detailitem gegroepeerd|detailitems gegroepeerd}', de: ' · {0} {0|Detailelement gruppiert|Detailelemente gruppiert}', fr: ' · {0} {0|élément de détail regroupé|éléments de détail regroupés}', es: ' · {0} {0|elemento de detalle agrupado|elementos de detalle agrupados}' },
    'tm-more-view': { en: '… {0} more in the treemap view', nl: '… {0} meer in de treemapweergave', de: '… {0} weitere in der Treemap-Ansicht', fr: '… {0} de plus dans la vue treemap', es: '… {0} más en la vista de treemap' },
    'tm-more-pie': { en: '… {0} more below the pie limit — drill into a folder to see them', nl: '… {0} meer onder de cirkellimiet — zoom in een map om ze te zien', de: '… {0} weitere unter dem Kuchendiagramm-Limit — in einen Ordner hineinzoomen, um sie zu sehen', fr: '… {0} de plus sous la limite du camembert — plongez dans un dossier pour les voir', es: '… {0} más bajo el límite del gráfico circular: entre en una carpeta para verlos' },
    'tm-smaller-one': { en: '{0} smaller item', nl: '{0} kleiner item', de: '{0} kleineres Element', fr: '{0} élément plus petit', es: '{0} elemento más pequeño' },
    'tm-smaller-many': { en: '{0} smaller items', nl: '{0} kleinere items', de: '{0} kleinere Elemente', fr: '{0} éléments plus petits', es: '{0} elementos más pequeños' },
    'tm-zoomed': { en: 'Zoomed into {0}. Escape or the Up button returns.', nl: 'Ingezoomd op {0}. Escape of de knop Omhoog gaat terug.', de: 'In {0} hineingezoomt. Escape oder die Schaltfläche Nach oben führt zurück.', fr: 'Zoom sur {0}. Échap ou le bouton Haut revient en arrière.', es: 'Ampliado a {0}. Escape o el botón Subir vuelve atrás.' },
    'tm-crumb-root': { en: 'treemap root', nl: 'treemapwortel', de: 'Treemap-Wurzel', fr: 'racine du treemap', es: 'raíz del treemap' },
    'tm-crumb-zoom': { en: 'zoom the treemap to this folder', nl: 'treemap zoomen naar deze map', de: 'Treemap auf diesen Ordner zoomen', fr: 'zoomer le treemap sur ce dossier', es: 'ampliar el treemap a esta carpeta' },
    'tm-crumb-title-root': { en: '{0} — treemap root', nl: '{0} — treemapwortel', de: '{0} — Treemap-Wurzel', fr: '{0} — racine du treemap', es: '{0} — raíz del treemap' },
    'tm-crumb-title-zoom': { en: '{0} — zoom the treemap to this folder', nl: '{0} — treemap zoomen naar deze map', de: '{0} — Treemap auf diesen Ordner zoomen', fr: '{0} — zoomer le treemap sur ce dossier', es: '{0} — ampliar el treemap a esta carpeta' },
    'kind-scan-root': { en: 'scan root', nl: 'scanwortel', de: 'Scan-Wurzel', fr: 'racine de l’analyse', es: 'raíz del análisis' },
    'kind-grouped': { en: 'grouped', nl: 'gegroepeerd', de: 'gruppiert', fr: 'regroupés', es: 'agrupados' },
    'tip-note-folder': { en: 'Click selects · double-click opens · right-click for more', nl: 'Klikken selecteert · dubbelklikken opent · rechtsklikken voor meer', de: 'Klicken wählt aus · Doppelklicken öffnet · Rechtsklick für mehr', fr: 'Un clic sélectionne · un double-clic ouvre · clic droit pour plus d’options', es: 'Un clic selecciona · doble clic abre · clic derecho para más opciones' },
    'tip-note-other': { en: 'Each is under {0}×{1} px. Double-click a folder to zoom in closer.', nl: 'Elk is kleiner dan {0}×{1} px. Dubbelklik op een map om verder in te zoomen.', de: 'Jedes ist unter {0}×{1} px. Einen Ordner doppelklicken, um näher hineinzuzoomen.', fr: 'Chacun mesure moins de {0}×{1} px. Double-cliquez un dossier pour zoomer davantage.', es: 'Cada uno mide menos de {0}×{1} px. Haga doble clic en una carpeta para ampliar más.' },
    'tip-bytes': { en: '{0} bytes', nl: '{0} bytes', de: '{0} Bytes', fr: '{0} octets', es: '{0} bytes' },
    'tip-bytes-disk': { en: '{0} bytes on disk', nl: '{0} bytes op schijf', de: '{0} Bytes auf dem Datenträger', fr: '{0} octets sur le disque', es: '{0} bytes en disco' },
    'tip-pct-unknown': { en: 'Share of the containing folder is unknown here', nl: 'Aandeel van de bevattende map is hier onbekend', de: 'Anteil am übergeordneten Ordner ist hier unbekannt', fr: 'La part dans le dossier parent est inconnue ici', es: 'La cuota de la carpeta contenedora es desconocida aquí' },
    'tip-pct-folder-long': { en: 'Share of the containing folder', nl: 'Aandeel van de bevattende map', de: 'Anteil am übergeordneten Ordner', fr: 'Part dans le dossier parent', es: 'Cuota de la carpeta contenedora' },
    'tip-files-tree': { en: 'Files in this folder tree', nl: 'Bestanden in deze mappenboom', de: 'Dateien in diesem Ordnerbaum', fr: 'Fichiers dans cet arbre de dossiers', es: 'Archivos en este árbol de carpetas' },
    'tip-folders-tree': { en: 'Folders in this folder tree', nl: 'Mappen in deze mappenboom', de: 'Ordner in diesem Ordnerbaum', fr: 'Dossiers dans cet arbre de dossiers', es: 'Carpetas en este árbol de carpetas' },
    'tip-attributes': { en: 'Attributes', nl: 'Attributen', de: 'Attribute', fr: 'Attributs', es: 'Atributos' },
    'tip-none': { en: 'none', nl: 'geen', de: 'keine', fr: 'aucun', es: 'ninguno' },
    'tip-no-flags-set': { en: 'No attribute flags set', nl: 'Geen attribuutvlaggen ingesteld', de: 'Keine Attribut-Flags gesetzt', fr: 'Aucun attribut défini', es: 'Sin indicadores de atributos' },
    'insp-est': { en: 'est. {0}', nl: 'geschat {0}', de: 'geschätzt {0}', fr: 'estimé {0}', es: 'est. {0}' },
    'insp-title-cost': { en: '{0} · allocated {1} bytes → est. {2} at {3}/GB (estimate, not a bill)', nl: '{0} · {1} bytes toegewezen → geschat {2} bij {3}/GB (schatting, geen factuur)', de: '{0} · {1} Bytes belegt → geschätzt {2} bei {3}/GB (Schätzung, keine Rechnung)', fr: '{0} · {1} octets alloués → estimé {2} à {3}/GB (estimation, pas une facture)', es: '{0} · {1} bytes asignados → est. {2} a {3}/GB (estimación, no es una factura)' },
    'col-title-name': { en: 'Name — click to sort', nl: 'Naam — klik om te sorteren', de: 'Name — zum Sortieren klicken', fr: 'Nom — cliquer pour trier', es: 'Nombre — clic para ordenar' },
    'col-title-size': { en: 'Logical size of the file or subtree', nl: 'Logische grootte van het bestand of de substructuur', de: 'Logische Größe der Datei oder des Teilbaums', fr: 'Taille logique du fichier ou du sous-arbre', es: 'Tamaño lógico del archivo o subárbol' },
    'col-title-pct': { en: 'Share of the current folder', nl: 'Aandeel van de huidige map', de: 'Anteil am aktuellen Ordner', fr: 'Part du dossier actuel', es: 'Cuota de la carpeta actual' },
    'col-title-alloc': { en: 'Allocated size on disk (clusters actually used)', nl: 'Toegewezen grootte op schijf (daadwerkelijk gebruikte clusters)', de: 'Belegte Größe auf dem Datenträger (tatsächlich genutzte Cluster)', fr: 'Taille allouée sur le disque (clusters réellement utilisés)', es: 'Tamaño asignado en disco (clústeres realmente usados)' },
    'col-title-cost': { en: 'Estimate: allocated bytes × price per GB (10⁹ bytes). Not a bill', nl: 'Schatting: toegewezen bytes × prijs per GB (10⁹ bytes). Geen factuur', de: 'Schätzung: belegte Bytes × Preis pro GB (10⁹ Bytes). Keine Rechnung', fr: 'Estimation : octets alloués × prix par GB (10⁹ octets). Pas une facture', es: 'Estimación: bytes asignados × precio por GB (10⁹ bytes). No es una factura' },
    'col-title-files': { en: 'Files in this subtree', nl: 'Bestanden in deze substructuur', de: 'Dateien in diesem Teilbaum', fr: 'Fichiers dans ce sous-arbre', es: 'Archivos en este subárbol' },
    'col-title-dirs': { en: 'Folders in this subtree', nl: 'Mappen in deze substructuur', de: 'Ordner in diesem Teilbaum', fr: 'Dossiers dans ce sous-arbre', es: 'Carpetas en este subárbol' },
    'col-title-mtime': { en: 'Last write time', nl: 'Laatste wijzigingstijd', de: 'Letzte Schreibzeit', fr: 'Dernière modification', es: 'Última hora de escritura' },
    'col-title-owner': { en: 'Owner, when the scan recorded one', nl: 'Eigenaar, wanneer de scan die heeft vastgelegd', de: 'Besitzer, sofern der Scan ihn erfasst hat', fr: 'Propriétaire, lorsque l’analyse l’a enregistré', es: 'Propietario, cuando el análisis lo registró' },
    'col-title-attrs': { en: 'Special attributes: compressed, sparse, hidden', nl: 'Speciale attributen: gecomprimeerd, sparse, verborgen', de: 'Besondere Attribute: komprimiert, sparse, versteckt', fr: 'Attributs spéciaux : compressé, sparse, caché', es: 'Atributos especiales: comprimido, disperso, oculto' },
    'col-title-flags': { en: 'Raw attribute flag word, exactly as the API sent it', nl: 'Ruw attribuutvlagwoord, precies zoals de API het stuurde', de: 'Rohes Attribut-Flagwort, genau wie von der API gesendet', fr: 'Mot brut des attributs, exactement tel que l’API l’a envoyé', es: 'Palabra bruta de atributos, exactamente como la envió la API' },
    'col-title-size-delta': { en: 'Size change since the previous scan of this folder — click to sort by it', nl: 'Groottewijziging sinds de vorige scan van deze map — klik om erop te sorteren', de: 'Größenänderung seit dem vorherigen Scan dieses Ordners — zum Sortieren klicken', fr: 'Variation de taille depuis l’analyse précédente de ce dossier — cliquer pour trier', es: 'Cambio de tamaño desde el análisis anterior de esta carpeta — clic para ordenar' },
    'col-always-shown': { en: '{0} — always shown', nl: '{0} — altijd getoond', de: '{0} — immer angezeigt', fr: '{0} — toujours affiché', es: '{0} — siempre visible' },
    'col-note-count': { en: '{0} of {1} shown', nl: '{0} van {1} getoond', de: '{0} von {1} angezeigt', fr: '{0} sur {1} affichées', es: '{0} de {1} mostradas' },
    'col-note-title': { en: 'The grid reports aria-colcount={0}. Name is always shown; a column the API has no data for (Owner, Est. cost) is only offered once that data exists.', nl: 'Het raster meldt aria-colcount={0}. Naam wordt altijd getoond; een kolom waarvoor de API geen gegevens heeft (Eigenaar, Geschatte kosten) wordt pas aangeboden als die gegevens bestaan.', de: 'Das Raster meldet aria-colcount={0}. Name wird immer angezeigt; eine Spalte ohne API-Daten (Besitzer, Geschätzte Kosten) wird erst angeboten, wenn diese Daten vorliegen.', fr: 'La grille indique aria-colcount={0}. Nom est toujours affiché ; une colonne sans données API (Propriétaire, Coût estimé) n’est proposée que lorsque ces données existent.', es: 'La rejilla indica aria-colcount={0}. Nombre siempre se muestra; una columna sin datos de la API (Propietario, Coste est.) solo se ofrece cuando esos datos existen.' },
    'group-images': { en: 'Images', nl: 'Afbeeldingen', de: 'Bilder', fr: 'Images', es: 'Imágenes' },
    'group-video': { en: 'Video', nl: 'Video', de: 'Video', fr: 'Vidéo', es: 'Vídeo' },
    'group-audio': { en: 'Audio', nl: 'Audio', de: 'Audio', fr: 'Audio', es: 'Audio' },
    'group-documents': { en: 'Documents', nl: 'Documenten', de: 'Dokumente', fr: 'Documents', es: 'Documentos' },
    'group-archives': { en: 'Archives', nl: 'Archieven', de: 'Archive', fr: 'Archives', es: 'Archivos comprimidos' },
    'group-code': { en: 'Code', nl: 'Code', de: 'Code', fr: 'Code', es: 'Código' },
    'group-other': { en: 'Other', nl: 'Overig', de: 'Sonstiges', fr: 'Autre', es: 'Otros' },
    'flt-desc-group': { en: 'the {0} filter', nl: 'het filter {0}', de: 'den Filter {0}', fr: 'le filtre {0}', es: 'el filtro {0}' },
    'flt-desc-hideempty': { en: 'hide empty folders', nl: 'lege mappen verbergen', de: 'leere Ordner ausblenden', fr: 'masquer les dossiers vides', es: 'ocultar carpetas vacías' },
    'flt-desc-minsize': { en: 'the {0} minimum', nl: 'het minimum {0}', de: 'das Minimum {0}', fr: 'le minimum {0}', es: 'el mínimo {0}' },
    'flt-join-and': { en: ' and ', nl: ' en ', de: ' und ', fr: ' et ', es: ' y ' },
    'flt-sum-rows': { en: '{0} of {1} rows', nl: '{0} van {1} rijen', de: '{0} von {1} Zeilen', fr: '{0} sur {1} lignes', es: '{0} de {1} filas' },
    'flt-sum-only': { en: '{0} only', nl: 'alleen {0}', de: 'nur {0}', fr: '{0} uniquement', es: 'solo {0}' },
    'flt-sum-empty': { en: 'empties hidden', nl: 'lege mappen verborgen', de: 'leere ausgeblendet', fr: 'vides masqués', es: 'vacías ocultas' },
    'flt-sum-hidden': { en: '{0} hidden', nl: '{0} verborgen', de: '{0} ausgeblendet', fr: '{0} masqués', es: '{0} ocultos' },
    'flt-sum-title': { en: '{0} — filters act on the rows on screen; the grid reports the filtered count.', nl: '{0} — filters werken op de rijen op het scherm; het raster meldt het gefilterde aantal.', de: '{0} — Filter wirken auf die sichtbaren Zeilen; das Raster meldet die gefilterte Anzahl.', fr: '{0} — les filtres agissent sur les lignes affichées ; la grille indique le nombre filtré.', es: '{0} — los filtros actúan sobre las filas en pantalla; la rejilla indica el recuento filtrado.' },
    'delta-title-history-unknown': { en: 'History stores the folder total per scan, not per-folder sizes — no row value to compare', nl: 'Geschiedenis bewaart het maptotaal per scan, niet per-mapgroottes — geen rijwaarde om te vergelijken', de: 'Der Verlauf speichert die Ordnersumme pro Scan, keine Ordnergrößen — kein Zeilenwert zum Vergleichen', fr: 'L’historique stocke le total du dossier par analyse, pas les tailles par dossier — aucune valeur de ligne à comparer', es: 'El historial guarda el total de la carpeta por análisis, no tamaños por carpeta: no hay valor de fila que comparar' },
    'delta-title-sample': { en: 'Not in the compared sample of the previous scan (64 children per folder, 40 000 nodes)', nl: 'Niet in de vergeleken steekproef van de vorige scan (64 onderliggende items per map, 40 000 knooppunten)', de: 'Nicht in der verglichenen Stichprobe des vorherigen Scans (64 untergeordnete Elemente pro Ordner, 40 000 Knoten)', fr: 'Absent de l’échantillon comparé de l’analyse précédente (64 enfants par dossier, 40 000 nœuds)', es: 'No está en la muestra comparada del análisis anterior (64 hijos por carpeta, 40 000 nodos)' },
    'delta-grew': { en: 'Grew by ', nl: 'Gegroeid met ', de: 'Gewachsen um ', fr: 'Augmenté de ', es: 'Creció ' },
    'delta-shrank': { en: 'Shrank by ', nl: 'Gekrompen met ', de: 'Geschrumpft um ', fr: 'Diminué de ', es: 'Se redujo ' },
    'delta-unchanged': { en: 'Unchanged — ', nl: 'Ongewijzigd — ', de: 'Unverändert — ', fr: 'Inchangé — ', es: 'Sin cambios — ' },
    'delta-since': { en: ' since {0}', nl: ' sinds {0}', de: ' seit {0}', fr: ' depuis {0}', es: ' desde {0}' },
    'delta-src-scan': { en: 'scan of {0}', nl: 'scan van {0}', de: 'Scan von {0}', fr: 'analyse du {0}', es: 'análisis de {0}' },
    'delta-src-history': { en: 'history point {0}', nl: 'geschiedenispunt {0}', de: 'Verlaufspunkt {0}', fr: 'point d’historique {0}', es: 'punto del historial {0}' },
    'delta-btn-on': { en: 'Showing size changes — click for absolute sizes', nl: 'Toont groottewijzigingen — klik voor absolute groottes', de: 'Zeigt Größenänderungen — klicken für absolute Größen', fr: 'Affiche les variations de taille — cliquer pour les tailles absolues', es: 'Mostrando cambios de tamaño — clic para tamaños absolutos' },
    'delta-btn-off': { en: 'Show size changes since the previous scan of this folder instead of absolute sizes', nl: 'Toon groottewijzigingen sinds de vorige scan van deze map in plaats van absolute groottes', de: 'Größenänderungen seit dem vorherigen Scan dieses Ordners statt absoluter Größen anzeigen', fr: 'Afficher les variations de taille depuis l’analyse précédente de ce dossier au lieu des tailles absolues', es: 'Mostrar cambios de tamaño desde el análisis anterior de esta carpeta en lugar de tamaños absolutos' },
    'delta-waiting': { en: 'Δ waiting for a scan', nl: 'Δ wacht op een scan', de: 'Δ wartet auf einen Scan', fr: 'Δ en attente d’une analyse', es: 'Δ esperando un análisis' },
    'delta-reading': { en: 'Δ reading the previous scan…', nl: 'Δ vorige scan lezen…', de: 'Δ vorherigen Scan lesen…', fr: 'Δ lecture de l’analyse précédente…', es: 'Δ leyendo el análisis anterior…' },
    'delta-vs': { en: 'Δ vs {0}', nl: 'Δ t.o.v. {0}', de: 'Δ ggü. {0}', fr: 'Δ vs {0}', es: 'Δ vs {0}' },
    'delta-folder': { en: 'Δ folder {0} · no per-row data', nl: 'Δ map {0} · geen gegevens per rij', de: 'Δ Ordner {0} · keine Daten pro Zeile', fr: 'Δ dossier {0} · aucune donnée par ligne', es: 'Δ carpeta {0} · sin datos por fila' },
    'delta-none': { en: 'no previous scan', nl: 'geen vorige scan', de: 'kein vorheriger Scan', fr: 'aucune analyse précédente', es: 'no hay análisis anterior' },
    'previous-scan': { en: 'previous scan', nl: 'vorige scan', de: 'vorheriger Scan', fr: 'analyse précédente', es: 'análisis anterior' },
    'xp-start-level-one': { en: 'Expanding {0} level…', nl: '{0} niveau uitvouwen…', de: '{0} Ebene erweitern…', fr: 'Développement de {0} niveau…', es: 'Expandiendo {0} nivel…' },
    'xp-start-level-many': { en: 'Expanding {0} levels…', nl: '{0} niveaus uitvouwen…', de: '{0} Ebenen erweitern…', fr: 'Développement de {0} niveaux…', es: 'Expandiendo {0} niveles…' },
    'xp-start-size': { en: 'Expanding folders ≥ {0}…', nl: 'Mappen ≥ {0} uitvouwen…', de: 'Ordner ≥ {0} erweitern…', fr: 'Développement des dossiers ≥ {0}…', es: 'Expandiendo carpetas ≥ {0}…' },
    'xp-start-title': { en: 'Loads branches on demand; capped at {0} folders and {1} requests.', nl: 'Laadt takken op aanvraag; begrensd op {0} mappen en {1} verzoeken.', de: 'Lädt Zweige bei Bedarf; begrenzt auf {0} Ordner und {1} Anfragen.', fr: 'Charge les branches à la demande ; plafonné à {0} dossiers et {1} requêtes.', es: 'Carga ramas bajo demanda; limitado a {0} carpetas y {1} solicitudes.' },
    'xp-progress': { en: 'Expanding · {0} {0|folder|folders}, {1} {1|branch request|branch requests}…', nl: 'Uitvouwen · {0} {0|map|mappen}, {1} {1|takverzoek|takverzoeken}…', de: 'Erweitern · {0} Ordner, {1} {1|Zweigabfrage|Zweigabfragen}…', fr: 'Développement · {0} {0|dossier|dossiers}, {1} {1|requête de branche|requêtes de branches}…', es: 'Expandiendo · {0} {0|carpeta|carpetas}, {1} {1|solicitud de rama|solicitudes de rama}…' },
    'xp-progress-title': { en: 'The tree keeps rendering only the visible rows.', nl: 'De boom blijft alleen de zichtbare rijen weergeven.', de: 'Der Baum rendert weiterhin nur die sichtbaren Zeilen.', fr: 'L’arbre ne rend toujours que les lignes visibles.', es: 'El árbol sigue mostrando solo las filas visibles.' },
    'xp-stopped': { en: 'Expansion stopped', nl: 'Uitvouwen gestopt', de: 'Erweitern gestoppt', fr: 'Développement arrêté', es: 'Expansión detenida' },
    'xp-none-at-size': { en: 'No folder is at least {0}', nl: 'Geen map is minstens {0}', de: 'Kein Ordner ist mindestens {0}', fr: 'Aucun dossier ne fait au moins {0}', es: 'Ninguna carpeta mide al menos {0}' },
    'xp-nothing': { en: 'Nothing left to expand', nl: 'Niets meer uit te vouwen', de: 'Nichts mehr zu erweitern', fr: 'Rien d’autre à développer', es: 'Nada más que expandir' },
    'xp-expanded-one': { en: 'Expanded {0} folder', nl: '{0} map uitgevouwen', de: '{0} Ordner erweitert', fr: '{0} dossier développé', es: '{0} carpeta expandida' },
    'xp-expanded-many': { en: 'Expanded {0} folders', nl: '{0} mappen uitgevouwen', de: '{0} Ordner erweitert', fr: '{0} dossiers développés', es: '{0} carpetas expandidas' },
    'xp-capped': { en: ' (stopped at the {0}-folder / {1}-request cap)', nl: ' (gestopt bij de limiet van {0} mappen / {1} verzoeken)', de: ' (gestoppt am Limit von {0} Ordnern / {1} Anfragen)', fr: ' (arrêté au plafond de {0} dossiers / {1} requêtes)', es: ' (detenido en el límite de {0} carpetas / {1} solicitudes)' },
    'xp-status-title-suffix': { en: '{0} — the tree mounts only the rows on screen.', nl: '{0} — de boom monteert alleen de rijen op het scherm.', de: '{0} — der Baum baut nur die Zeilen auf dem Bildschirm ein.', fr: '{0} — l’arbre ne monte que les lignes à l’écran.', es: '{0} — el árbol monta solo las filas en pantalla.' },
    'grp-btn-title': { en: '{0} — {1} in {2} files. {3}', nl: '{0} — {1} in {2} bestanden. {3}', de: '{0} — {1} in {2} Dateien. {3}', fr: '{0} — {1} dans {2} fichiers. {3}', es: '{0} — {1} en {2} archivos. {3}' },
    'grp-btn-clear': { en: 'Click to clear this filter.', nl: 'Klik om dit filter te wissen.', de: 'Klicken, um diesen Filter zu entfernen.', fr: 'Cliquer pour effacer ce filtre.', es: 'Clic para quitar este filtro.' },
    'grp-btn-filter': { en: 'Click to show only these files in the contents table.', nl: 'Klik om alleen deze bestanden in de inhoudstabel te tonen.', de: 'Klicken, um nur diese Dateien in der Inhaltstabelle anzuzeigen.', fr: 'Cliquer pour n’afficher que ces fichiers dans le tableau du contenu.', es: 'Clic para mostrar solo estos archivos en la tabla de contenidos.' },
    'grp-no-exts': { en: 'No extensions in this scan.', nl: 'Geen extensies in deze scan.', de: 'Keine Erweiterungen in diesem Scan.', fr: 'Aucune extension dans cette analyse.', es: 'No hay extensiones en este análisis.' },
    'grp-summary': { en: '{0} · {1} extensions{2}', nl: '{0} · {1} extensies{2}', de: '{0} · {1} Erweiterungen{2}', fr: '{0} · {1} extensions{2}', es: '{0} · {1} extensiones{2}' },
    'grp-summary-capped': { en: ' (first 500 — API cap)', nl: ' (eerste 500 — API-limiet)', de: ' (erste 500 — API-Limit)', fr: ' (500 premières — limite API)', es: ' (primeras 500 — límite API)' },
    'grp-meta': { en: '{0} in 7 groups', nl: '{0} in 7 groepen', de: '{0} in 7 Gruppen', fr: '{0} en 7 groupes', es: '{0} en 7 grupos' },
    'grp-meta-title': { en: 'File-type groups over the whole scan. Logical bytes; the extension list is capped at 500 entries by the API.', nl: 'Bestandstypegroepen over de hele scan. Logische bytes; de extensielijst is door de API begrensd op 500 items.', de: 'Dateitypgruppen über den gesamten Scan. Logische Bytes; die Erweiterungsliste ist von der API auf 500 Einträge begrenzt.', fr: 'Groupes de types de fichiers sur toute l’analyse. Octets logiques ; la liste des extensions est plafonnée à 500 entrées par l’API.', es: 'Grupos de tipos de archivo en todo el análisis. Bytes lógicos; la lista de extensiones está limitada a 500 entradas por la API.' },
    'grp-exts-aria': { en: '{0} {0|extension|extensions}', nl: '{0} {0|extensie|extensies}', de: '{0} {0|Erweiterung|Erweiterungen}', fr: '{0} {0|extension|extensions}', es: '{0} {0|extensión|extensiones}' },
    'grp-saved': { en: 'Saved — {0} {0|extension|extensions} mapped.', nl: 'Opgeslagen — {0} {0|extensie|extensies} toegewezen.', de: 'Gespeichert — {0} {0|Erweiterung|Erweiterungen} zugeordnet.', fr: 'Enregistré — {0} {0|extension associée|extensions associées}.', es: 'Guardado — {0} {0|extensión asignada|extensiones asignadas}.' },
    'grp-defaults-restored': { en: 'Defaults restored.', nl: 'Standaardwaarden hersteld.', de: 'Standardwerte wiederhergestellt.', fr: 'Valeurs par défaut rétablies.', es: 'Valores predeterminados restaurados.' },
    'own-open-folder': { en: 'Open a folder to see who owns its contents.', nl: 'Open een map om te zien wie de inhoud bezit.', de: 'Einen Ordner öffnen, um zu sehen, wem sein Inhalt gehört.', fr: 'Ouvrez un dossier pour voir à qui appartient son contenu.', es: 'Abra una carpeta para ver quién es dueño de su contenido.' },
    'own-resolving': { en: 'Resolving owners from the file system…', nl: 'Eigenaren uit het bestandssysteem opzoeken…', de: 'Besitzer werden aus dem Dateisystem ermittelt…', fr: 'Résolution des propriétaires depuis le système de fichiers…', es: 'Resolviendo propietarios desde el sistema de archivos…' },
    'own-failed': { en: 'Could not resolve owners: {0}', nl: 'Kon eigenaren niet bepalen: {0}', de: 'Besitzer konnten nicht ermittelt werden: {0}', fr: 'Impossible de résoudre les propriétaires : {0}', es: 'No se pudieron resolver los propietarios: {0}' },
    'own-unresolved-label': { en: 'Unresolved', nl: 'Niet bepaald', de: 'Ungeklärt', fr: 'Non résolu', es: 'Sin resolver' },
    'own-row-title': { en: '{0} · {1} items · {2}{3}', nl: '{0} · {1} items · {2}{3}', de: '{0} · {1} Einträge · {2}{3}', fr: '{0} · {1} éléments · {2}{3}', es: '{0} · {1} elementos · {2}{3}' },
    'own-row-est': { en: ' · est. {0}', nl: ' · geschat {0}', de: ' · geschätzt {0}', fr: ' · estimé {0}', es: ' · est. {0}' },
    'own-no-rows': { en: 'No rows loaded in this folder yet.', nl: 'Nog geen rijen geladen in deze map.', de: 'In diesem Ordner wurden noch keine Zeilen geladen.', fr: 'Aucune ligne chargée dans ce dossier pour l’instant.', es: 'Aún no hay filas cargadas en esta carpeta.' },
    'own-partial': { en: ' · {0} of {1} rows loaded', nl: ' · {0} van {1} rijen geladen', de: ' · {0} von {1} Zeilen geladen', fr: ' · {0} sur {1} lignes chargées', es: ' · {0} de {1} filas cargadas' },
    'own-summary': { en: '{0} owners · {1}{2}{3}', nl: '{0} eigenaren · {1}{2}{3}', de: '{0} Besitzer · {1}{2}{3}', fr: '{0} propriétaires · {1}{2}{3}', es: '{0} propietarios · {1}{2}{3}' },
    'own-summary-one': { en: '{0} owner · {1}{2}{3}', nl: '{0} eigenaar · {1}{2}{3}', de: '{0} Besitzer · {1}{2}{3}', fr: '{0} propriétaire · {1}{2}{3}', es: '{0} propietario · {1}{2}{3}' },
    'own-summary-unresolved': { en: ' · {0} unresolved', nl: ' · {0} niet bepaald', de: ' · {0} ungeklärt', fr: ' · {0} non résolus', es: ' · {0} sin resolver' },
    'own-meta': { en: '{0} owners · {1}', nl: '{0} eigenaren · {1}', de: '{0} Besitzer · {1}', fr: '{0} propriétaires · {1}', es: '{0} propietarios · {1}' },
    'own-meta-one': { en: '{0} owner · {1}', nl: '{0} eigenaar · {1}', de: '{0} Besitzer · {1}', fr: '{0} propriétaire · {1}', es: '{0} propietario · {1}' },
    'own-meta-title': { en: 'Space in this folder grouped by owner. The percentage column is of the folder, not of the volume; owners have no quota column because the API exposes no quota data.', nl: 'Ruimte in deze map gegroepeerd per eigenaar. De percentagekolom is van de map, niet van het volume; eigenaren hebben geen quotakolom omdat de API geen quotagegevens levert.', de: 'Speicher in diesem Ordner nach Besitzer gruppiert. Die Prozentspalte bezieht sich auf den Ordner, nicht auf das Volume; Besitzer haben keine Quotenspalte, da die API keine Quotendaten liefert.', fr: 'Espace de ce dossier groupé par propriétaire. La colonne de pourcentage concerne le dossier, pas le volume ; les propriétaires n’ont pas de colonne de quota car l’API n’expose aucune donnée de quota.', es: 'Espacio en esta carpeta agrupado por propietario. La columna de porcentaje es de la carpeta, no del volumen; los propietarios no tienen columna de cuota porque la API no expone datos de cuota.' },
    'roots-one': { en: '{0} root', nl: '{0} wortel', de: '{0} Wurzel', fr: '{0} racine', es: '{0} raíz' },
    'roots-many': { en: '{0} roots', nl: '{0} wortels', de: '{0} Wurzeln', fr: '{0} racines', es: '{0} raíces' },
    'root-open-title': { en: '{0} — open this root in the tree', nl: '{0} — deze wortel in de boom openen', de: '{0} — diese Wurzel im Baum öffnen', fr: '{0} — ouvrir cette racine dans l’arbre', es: '{0} — abrir esta raíz en el árbol' },
    'root-label': { en: '(root)', nl: '(wortel)', de: '(Wurzel)', fr: '(racine)', es: '(raíz)' },
    'age-year': { en: '{0} year', nl: '{0} jaar', de: '{0} Jahr', fr: '{0} an', es: '{0} año' },
    'age-years': { en: '{0} years', nl: '{0} jaar', de: '{0} Jahre', fr: '{0} ans', es: '{0} años' },
    'age-month': { en: '{0} month', nl: '{0} maand', de: '{0} Monat', fr: '{0} mois', es: '{0} mes' },
    'age-months': { en: '{0} months', nl: '{0} maanden', de: '{0} Monate', fr: '{0} mois', es: '{0} meses' },
    'age-day': { en: '{0} day', nl: '{0} dag', de: '{0} Tag', fr: '{0} jour', es: '{0} día' },
    'age-days': { en: '{0} days', nl: '{0} dagen', de: '{0} Tage', fr: '{0} jours', es: '{0} días' },
    'rel-just-now': { en: 'just now', nl: 'zojuist', de: 'gerade eben', fr: 'à l’instant', es: 'ahora mismo' },
    'rel-m': { en: '{0} m ago', nl: '{0} min geleden', de: 'vor {0} Min.', fr: 'il y a {0} min', es: 'hace {0} min' },
    'rel-h': { en: '{0} h ago', nl: '{0} u geleden', de: 'vor {0} Std.', fr: 'il y a {0} h', es: 'hace {0} h' },
    'rel-d': { en: '{0} d ago', nl: '{0} d geleden', de: 'vor {0} T.', fr: 'il y a {0} j', es: 'hace {0} d' },
    'fh-title': { en: 'Search history', nl: 'Zoekgeschiedenis', de: 'Suchverlauf', fr: 'Historique des recherches', es: 'Historial de búsquedas' },
    'fh-clear': { en: 'Clear history', nl: 'Geschiedenis wissen', de: 'Verlauf löschen', fr: 'Effacer l’historique', es: 'Borrar historial' },
    'fh-pinned': { en: 'Pinned', nl: 'Vastgezet', de: 'Angeheftet', fr: 'Épinglées', es: 'Fijadas' },
    'fh-recent': { en: 'Recent', nl: 'Recent', de: 'Zuletzt', fr: 'Récentes', es: 'Recientes' },
    'fh-empty': { en: 'No searches yet. Run one and it is remembered here with its time.', nl: 'Nog geen zoekopdrachten. Voer er een uit en hij wordt hier met tijd onthouden.', de: 'Noch keine Suchen. Eine ausführen und sie wird hier mit Zeit gemerkt.', fr: 'Aucune recherche pour l’instant. Lancez-en une et elle est mémorisée ici avec son heure.', es: 'Aún no hay búsquedas. Ejecute una y se recordará aquí con su hora.' },
    'fh-pin-aria': { en: '{0} search {1}', nl: '{0} zoekopdracht {1}', de: '{0} Suche {1}', fr: '{0} la recherche {1}', es: '{0} búsqueda {1}' },
    'ext-error': { en: 'Could not read the extension table: {0}', nl: 'Kon de extensietabel niet lezen: {0}', de: 'Die Erweiterungstabelle konnte nicht gelesen werden: {0}', fr: 'Impossible de lire la table des extensions : {0}', es: 'No se pudo leer la tabla de extensiones: {0}' },
    'ext-meta': { en: '{0} {0|extension|extensions} · {1}', nl: '{0} {0|extensie|extensies} · {1}', de: '{0} {0|Erweiterung|Erweiterungen} · {1}', fr: '{0} {0|extension|extensions} · {1}', es: '{0} {0|extensión|extensiones} · {1}' },
    'ext-meta-title': { en: 'Extensions by total logical size across the whole scan', nl: 'Extensies op totale logische grootte over de hele scan', de: 'Erweiterungen nach gesamter logischer Größe über den gesamten Scan', fr: 'Extensions par taille logique totale sur toute l’analyse', es: 'Extensiones por tamaño lógico total en todo el análisis' },
    'ext-none': { en: '(none)', nl: '(geen)', de: '(keine)', fr: '(aucune)', es: '(ninguna)' },
    'ages-meta': { en: '{0} across {1} age buckets', nl: '{0} over {1} leeftijdsgroepen', de: '{0} über {1} Altersbereiche', fr: '{0} sur {1} tranches d’âge', es: '{0} en {1} rangos de antigüedad' },
    'ages-meta-title-custom': { en: 'Files grouped by last-write time on your cut points ({0} days). Sizes are logical bytes; nothing was rescanned.', nl: 'Bestanden gegroepeerd op laatste wijzigingstijd op uw grenzen ({0} dagen). Groottes zijn logische bytes; er is niets opnieuw gescand.', de: 'Dateien nach letzter Schreibzeit an Ihren Grenzwerten gruppiert ({0} Tage). Größen sind logische Bytes; nichts wurde neu gescannt.', fr: 'Fichiers groupés par dernière écriture selon vos seuils ({0} jours). Les tailles sont des octets logiques ; rien n’a été réanalysé.', es: 'Archivos agrupados por última escritura según sus cortes ({0} días). Los tamaños son bytes lógicos; no se volvió a analizar nada.' },
    'ages-meta-title-fixed': { en: 'Files grouped by last-write time. Sizes are logical bytes; nothing was rescanned.', nl: 'Bestanden gegroepeerd op laatste wijzigingstijd. Groottes zijn logische bytes; er is niets opnieuw gescand.', de: 'Dateien nach letzter Schreibzeit gruppiert. Größen sind logische Bytes; nichts wurde neu gescannt.', fr: 'Fichiers groupés par dernière écriture. Les tailles sont des octets logiques ; rien n’a été réanalysé.', es: 'Archivos agrupados por última hora de escritura. Los tamaños son bytes lógicos; no se volvió a analizar nada.' },
    'ages-hint-custom': { en: 'The server re-bucketed the finished scan on these cut points.', nl: 'De server heeft de voltooide scan opnieuw ingedeeld op deze grenzen.', de: 'Der Server hat den fertigen Scan anhand dieser Grenzwerte neu gruppiert.', fr: 'Le serveur a regroupé l’analyse terminée selon ces seuils.', es: 'El servidor reagrupó el análisis terminado según estos cortes.' },
    'ages-hint-fixed': { en: 'This server ignored the cut points; showing its fixed buckets.', nl: 'Deze server heeft de grenzen genegeerd; vaste groepen worden getoond.', de: 'Dieser Server hat die Grenzwerte ignoriert; es werden feste Bereiche angezeigt.', fr: 'Ce serveur a ignoré les seuils ; affichage de ses tranches fixes.', es: 'Este servidor ignoró los cortes; se muestran sus rangos fijos.' },
    'top-meta': { en: '{0} {0|largest file|largest files}', nl: '{0} {0|grootste bestand|grootste bestanden}', de: '{0} {0|größte Datei|größte Dateien}', fr: '{0} {0|plus gros fichier|plus gros fichiers}', es: '{0} {0|archivo más grande|archivos más grandes}' },
    'top-meta-title': { en: 'The largest individual files in the scan', nl: 'De grootste afzonderlijke bestanden in de scan', de: 'Die größten einzelnen Dateien im Scan', fr: 'Les plus gros fichiers individuels de l’analyse', es: 'Los archivos individuales más grandes del análisis' },
    'path-copy-title': { en: '{0} — click to copy', nl: '{0} — klik om te kopiëren', de: '{0} — zum Kopieren klicken', fr: '{0} — cliquer pour copier', es: '{0} — clic para copiar' },
    'dup-hashing': { en: 'Hashing candidate files…', nl: 'Kandidaatbestanden hashen…', de: 'Kandidatendateien werden gehasht…', fr: 'Hachage des fichiers candidats…', es: 'Calculando hash de archivos candidatos…' },
    'dup-no-groups': { en: 'No duplicate groups at this threshold.', nl: 'Geen dubbele groepen bij deze drempel.', de: 'Keine Duplikatgruppen bei diesem Schwellenwert.', fr: 'Aucun groupe de doublons à ce seuil.', es: 'No hay grupos duplicados con este umbral.' },
    'dup-summary': { en: '{0} {0|group|groups} · {1} reclaimable', nl: '{0} {0|groep|groepen} · {1} terug te winnen', de: '{0} {0|Gruppe|Gruppen} · {1} rückgewinnbar', fr: '{0} {0|groupe|groupes} · {1} récupérables', es: '{0} {0|grupo|grupos} · {1} recuperables' },
    'dup-wasted': { en: '{0} wasted', nl: '{0} verspild', de: '{0} verschwendet', fr: '{0} gaspillés', es: '{0} desperdiciados' },
    'dup-more-copies': { en: '… {0} {0|more copy|more copies}', nl: '… {0} {0|extra kopie|meer kopieën}', de: '… {0} {0|weitere Kopie|weitere Kopien}', fr: '… {0} {0|copie de plus|copies de plus}', es: '… {0} {0|copia más|copias más}' },
    'dup-meta': { en: '{0} reclaimable', nl: '{0} terug te winnen', de: '{0} rückgewinnbar', fr: '{0} récupérables', es: '{0} recuperables' },
    'dup-meta-title': { en: 'Space reclaimable by keeping one copy of each duplicate group', nl: 'Ruimte die vrijkomt door één kopie van elke dubbele groep te bewaren', de: 'Speicher, der durch Behalten einer Kopie je Duplikatgruppe frei wird', fr: 'Espace récupérable en conservant une copie de chaque groupe de doublons', es: 'Espacio recuperable conservando una copia de cada grupo de duplicados' },
    'dup-meta-none': { en: 'No duplicate groups at this threshold', nl: 'Geen dubbele groepen bij deze drempel', de: 'Keine Duplikatgruppen bei diesem Schwellenwert', fr: 'Aucun groupe de doublons à ce seuil', es: 'No hay grupos duplicados con este umbral' },
    'diff-comparing': { en: 'Comparing…', nl: 'Vergelijken…', de: 'Vergleichen…', fr: 'Comparaison…', es: 'Comparando…' },
    'diff-total': { en: 'total {0} ({1} → {2})', nl: 'totaal {0} ({1} → {2})', de: 'gesamt {0} ({1} → {2})', fr: 'total {0} ({1} → {2})', es: 'total {0} ({1} → {2})' },
    'diff-changed': { en: '{0} {0|changed item|changed items}', nl: '{0} {0|gewijzigd item|gewijzigde items}', de: '{0} {0|geänderter Eintrag|geänderte Einträge}', fr: '{0} {0|élément modifié|éléments modifiés}', es: '{0} {0|elemento modificado|elementos modificados}' },
    'diff-changed-title': { en: 'Largest changes to files and folders', nl: 'Grootste wijzigingen in bestanden en mappen', de: 'Größte Änderungen an Dateien und Ordnern', fr: 'Principales modifications des fichiers et dossiers', es: 'Mayores cambios en archivos y carpetas' },
    'recent-open-title': { en: '{0} — open this scan', nl: '{0} — deze scan openen', de: '{0} — diesen Scan öffnen', fr: '{0} — ouvrir cette analyse', es: '{0} — abrir este análisis' },
    'recent-meta': { en: '{0} · {1} {1|file|files} · {2}', nl: '{0} · {1} {1|bestand|bestanden} · {2}', de: '{0} · {1} {1|Datei|Dateien} · {2}', fr: '{0} · {1} {1|fichier|fichiers} · {2}', es: '{0} · {1} {1|archivo|archivos} · {2}' },
    'help-meta': { en: ' — on {0} ({1}), {2} in memory', nl: ' — op {0} ({1}), {2} in het geheugen', de: ' — auf {0} ({1}), {2} im Speicher', fr: ' — sur {0} ({1}), {2} en mémoire', es: ' — en {0} ({1}), {2} en memoria' },
    'help-h-does': { en: 'What this page does', nl: 'Wat deze pagina doet', de: 'Was diese Seite macht', fr: 'Ce que fait cette page', es: 'Qué hace esta página' },
    'help-intro': { en: 'Reads the folders you choose and shows what takes up the space: as a list, as a chart, by file type, by age and by duplicates, and compared with an earlier scan. Results stay in memory; nothing is written unless you export or save a snapshot.', nl: 'Leest de mappen die u kiest en laat zien wat de ruimte inneemt: als lijst, als grafiek, per bestandstype, op leeftijd en per duplicaat, en vergeleken met een eerdere scan. Resultaten blijven in het geheugen; er wordt niets geschreven tenzij u exporteert of een momentopname bewaart.', de: 'Liest die von Ihnen gewählten Ordner und zeigt, was den Platz belegt: als Liste, als Diagramm, nach Dateityp, nach Alter und nach Duplikaten sowie im Vergleich mit einem früheren Scan. Die Ergebnisse bleiben im Speicher; geschrieben wird nur, wenn Sie exportieren oder einen Snapshot sichern.', fr: 'Lit les dossiers que vous choisissez et montre ce qui occupe l’espace : en liste, en graphique, par type de fichier, par âge et par doublons, et par rapport à une analyse précédente. Les résultats restent en mémoire ; rien n’est écrit sauf si vous exportez ou enregistrez un instantané.', es: 'Lee las carpetas que usted elige y muestra qué ocupa el espacio: como lista, como gráfico, por tipo de archivo, por antigüedad y por duplicados, y comparado con un análisis anterior. Los resultados quedan en memoria; no se escribe nada salvo que exporte o guarde una instantánea.' },
    'help-h-never': { en: 'What it never does', nl: 'Wat het nooit doet', de: 'Was sie niemals macht', fr: 'Ce qu’elle ne fait jamais', es: 'Lo que nunca hace' },
    'help-n1': { en: 'It sends nothing: no usage data, no statistics, no crash reports.', nl: 'Er wordt niets verstuurd: geen gebruiksgegevens, geen statistieken, geen crashrapporten.', de: 'Sie sendet nichts: keine Nutzungsdaten, keine Statistiken, keine Absturzberichte.', fr: 'Elle n’envoie rien : ni données d’utilisation, ni statistiques, ni rapports de plantage.', es: 'No envía nada: ni datos de uso, ni estadísticas, ni informes de errores.' },
    'help-n2': { en: 'It does not use the internet: the page talks only to the program on this computer.', nl: 'Er wordt geen internet gebruikt: de pagina praat alleen met het programma op deze computer.', de: 'Sie nutzt kein Internet: Die Seite spricht nur mit dem Programm auf diesem Computer.', fr: 'Elle n’utilise pas Internet : la page ne communique qu’avec le programme sur cet ordinateur.', es: 'No usa Internet: la página solo se comunica con el programa de este equipo.' },
    'help-n3': { en: 'It loads no fonts, scripts or images from elsewhere.', nl: 'Er worden geen lettertypen, scripts of afbeeldingen van elders geladen.', de: 'Sie lädt keine Schriften, Skripte oder Bilder von anderswo.', fr: 'Elle ne charge ni police, ni script, ni image venant d’ailleurs.', es: 'No carga fuentes, scripts ni imágenes de otros sitios.' },
    'help-n4': { en: 'It never deletes, moves or renames a file; it only reads them.', nl: 'Er worden nooit bestanden verwijderd, verplaatst of hernoemd; ze worden alleen gelezen.', de: 'Sie löscht, verschiebt oder benennt niemals Dateien um; sie liest sie nur.', fr: 'Elle ne supprime, ne déplace et ne renomme jamais de fichier ; elle ne fait que les lire.', es: 'Nunca borra, mueve ni cambia el nombre de un archivo; solo los lee.' },
    'help-h-keys': { en: 'Keyboard', nl: 'Toetsenbord', de: 'Tastatur', fr: 'Clavier', es: 'Teclado' },
    'help-k-enter': { en: 'Start the scan from the path field; open the folder in the tree or the list', nl: 'De scan starten vanuit het padveld; de map openen in de boom of de lijst', de: 'Den Scan im Pfadfeld starten; den Ordner im Baum oder in der Liste öffnen', fr: 'Lancer l’analyse depuis le champ du chemin ; ouvrir le dossier dans l’arborescence ou la liste', es: 'Iniciar el análisis desde el campo de ruta; abrir la carpeta en el árbol o la lista' },
    'help-k-esc': { en: 'Close this window, a menu, a tooltip or a message', nl: 'Dit venster, een menu, knopinfo of een melding sluiten', de: 'Dieses Fenster, ein Menü, eine Kurzinfo oder eine Meldung schließen', fr: 'Fermer cette fenêtre, un menu, une info-bulle ou un message', es: 'Cerrar esta ventana, un menú, una ayuda emergente o un mensaje' },
    'help-k-copy': { en: 'Copy the selected row for a spreadsheet', nl: 'De geselecteerde rij kopiëren voor een spreadsheet', de: 'Die ausgewählte Zeile für eine Tabellenkalkulation kopieren', fr: 'Copier la ligne sélectionnée pour un tableur', es: 'Copiar la fila seleccionada para una hoja de cálculo' },
    'help-k-arrows': { en: 'Move through the tree, the list and the pieces of the map', nl: 'Door de boom, de lijst en de delen van de kaart lopen', de: 'Durch den Baum, die Liste und die Teile der Karte gehen', fr: 'Parcourir l’arborescence, la liste et les éléments de la carte', es: 'Recorrer el árbol, la lista y las piezas del mapa' },
    'help-k-home': { en: 'Go to the first or last row, piece or tab', nl: 'Naar de eerste of laatste rij, het eerste of laatste deel of tabblad gaan', de: 'Zur ersten oder letzten Zeile, zum ersten oder letzten Teil oder Tab gehen', fr: 'Aller à la première ou à la dernière ligne, pièce ou onglet', es: 'Ir a la primera o la última fila, pieza o pestaña' },
    'help-k-space': { en: 'Open or close the folder in the tree; select the piece of the map', nl: 'De map in de boom in- of uitklappen; het deel van de kaart selecteren', de: 'Den Ordner im Baum auf- oder zuklappen; den Teil der Karte auswählen', fr: 'Développer ou réduire le dossier dans l’arborescence ; sélectionner l’élément de la carte', es: 'Expandir o contraer la carpeta en el árbol; seleccionar la pieza del mapa' },
    'help-k-tabs': { en: 'Move between scans at the top or views at the bottom; Delete closes the scan', nl: 'Tussen scans bovenaan of weergaven onderaan wisselen; Delete sluit de scan', de: 'Zwischen Scans oben oder Ansichten unten wechseln; Entf schließt den Scan', fr: 'Passer d’une analyse à l’autre en haut ou d’une vue à l’autre en bas ; Suppr ferme l’analyse', es: 'Cambiar entre análisis arriba o vistas abajo; Supr cierra el análisis' },
    'help-k-up': { en: 'Go up one folder', nl: 'Eén map omhoog gaan', de: 'Einen Ordner nach oben gehen', fr: 'Remonter d’un dossier', es: 'Subir una carpeta' },
    'help-k-type': { en: 'Jump to the next folder that starts with it', nl: 'Naar de volgende map springen die ermee begint', de: 'Zum nächsten Ordner springen, der damit beginnt', fr: 'Aller au dossier suivant qui commence par cette lettre', es: 'Saltar a la siguiente carpeta que empieza por ella' },
    'help-key-arrows': { en: 'Arrow keys', nl: 'Pijltoetsen', de: 'Pfeiltasten', fr: 'Flèches', es: 'Flechas' },
    'help-key-arrows-tabs': { en: 'Arrow keys on tabs', nl: 'Pijltoetsen op tabbladen', de: 'Pfeiltasten auf Tabs', fr: 'Flèches sur les onglets', es: 'Flechas en las pestañas' },
    'help-key-space': { en: 'Space', nl: 'Spatie', de: 'Leertaste', fr: 'Espace', es: 'Espacio' },
    'help-key-back': { en: 'Backspace, or Escape on the map', nl: 'Backspace, of Escape op de kaart', de: 'Rücktaste oder Escape auf der Karte', fr: 'Retour arrière, ou Échap sur la carte', es: 'Retroceso, o Escape en el mapa' },
    'help-key-letter': { en: 'A letter in the tree', nl: 'Een letter in de boom', de: 'Ein Buchstabe im Baum', fr: 'Une lettre dans l’arborescence', es: 'Una letra en el árbol' },
    'help-h-key': { en: 'The key in the address', nl: 'De sleutel in het adres', de: 'Der Schlüssel in der Adresse', fr: 'La clé dans l’adresse', es: 'La clave en la dirección' },
    'help-key-why': { en: 'Started from a command line, the program prints an address with a key in it. Only someone with that address can open this page, so do not share it. Opening it once is enough, and the key is a new one at every start.', nl: 'Vanaf de opdrachtregel gestart toont het programma een adres met een sleutel erin. Alleen wie dat adres heeft kan deze pagina openen, dus deel het niet. Eén keer openen is genoeg, en bij elke start is de sleutel nieuw.', de: 'Von der Befehlszeile gestartet, zeigt das Programm eine Adresse mit einem Schlüssel darin. Nur wer diese Adresse hat, kann diese Seite öffnen; geben Sie sie also nicht weiter. Einmal öffnen genügt, und bei jedem Start ist der Schlüssel neu.', fr: 'Lancé depuis une ligne de commande, le programme affiche une adresse contenant une clé. Seule une personne disposant de cette adresse peut ouvrir cette page : ne la partagez pas. L’ouvrir une fois suffit, et la clé change à chaque démarrage.', es: 'Iniciado desde la línea de comandos, el programa muestra una dirección con una clave. Solo quien tenga esa dirección puede abrir esta página, así que no la comparta. Basta con abrirla una vez, y la clave es nueva en cada inicio.' },
    'help-scans-one': { en: '{0} scan', nl: '{0} scan', de: '{0} Scan', fr: '{0} analyse', es: '{0} análisis' },
    'help-scans-many': { en: '{0} scans', nl: '{0} scans', de: '{0} Scans', fr: '{0} analyses', es: '{0} análisis' },
    'this-machine': { en: 'this machine', nl: 'deze machine', de: 'diesem Rechner', fr: 'cette machine', es: 'esta máquina' },
    'diag-engine-title': { en: 'Requested engine: {0} · used engine: {1}', nl: 'Gevraagde engine: {0} · gebruikte engine: {1}', de: 'Angeforderte Engine: {0} · verwendete Engine: {1}', fr: 'Moteur demandé : {0} · moteur utilisé : {1}', es: 'Motor solicitado: {0} · motor usado: {1}' },
    'diag-threads-req': { en: '{0} of {1} cores', nl: '{0} van {1} cores', de: '{0} von {1} Kernen', fr: '{0} sur {1} cœurs', es: '{0} de {1} núcleos' },
    'diag-threads-all': { en: 'all {0} cores', nl: 'alle {0} cores', de: 'alle {0} Kerne', fr: 'les {0} cœurs', es: 'los {0} núcleos' },
    'diag-threads-cores': { en: 'all cores', nl: 'alle cores', de: 'alle Kerne', fr: 'tous les cœurs', es: 'todos los núcleos' },
    'diag-threads-title': { en: 'Threads this page asked the server for (0 means every available core). navigator.hardwareConcurrency reports {0} logical processors.', nl: 'Threads die deze pagina bij de server heeft gevraagd (0 betekent elke beschikbare core). navigator.hardwareConcurrency meldt {0} logische processors.', de: 'Threads, die diese Seite beim Server angefordert hat (0 bedeutet jeder verfügbare Kern). navigator.hardwareConcurrency meldet {0} logische Prozessoren.', fr: 'Threads demandés au serveur par cette page (0 signifie tous les cœurs disponibles). navigator.hardwareConcurrency signale {0} processeurs logiques.', es: 'Hilos solicitados al servidor por esta página (0 significa todos los núcleos disponibles). navigator.hardwareConcurrency informa de {0} procesadores lógicos.' },
    'diag-threads-unknown': { en: 'an unknown number of', nl: 'een onbekend aantal', de: 'eine unbekannte Anzahl', fr: 'un nombre inconnu de', es: 'un número desconocido de' },
    'diag-prio-normal': { en: 'normal', nl: 'normaal', de: 'normal', fr: 'normale', es: 'normal' },
    'diag-prio-title': { en: 'volundex serve runs its scan threads at THREAD_PRIORITY_NORMAL unless the server was started with --priority. The HTTP API does not expose the live priority.', nl: 'volundex serve draait zijn scanthreads op THREAD_PRIORITY_NORMAL tenzij de server met --priority is gestart. De HTTP-API geeft de actuele prioriteit niet vrij.', de: 'volundex serve betreibt seine Scan-Threads mit THREAD_PRIORITY_NORMAL, sofern der Server nicht mit --priority gestartet wurde. Die HTTP-API gibt die aktuelle Priorität nicht preis.', fr: 'volundex serve exécute ses threads d’analyse en THREAD_PRIORITY_NORMAL sauf si le serveur a été lancé avec --priority. L’API HTTP n’expose pas la priorité en cours.', es: 'volundex serve ejecuta sus hilos de análisis con THREAD_PRIORITY_NORMAL salvo que el servidor se iniciara con --priority. La API HTTP no expone la prioridad en vivo.' },
    'diag-flags-title': { en: '{0} — {1}', nl: '{0} — {1}', de: '{0} — {1}', fr: '{0} — {1}', es: '{0} — {1}' },
    'the-target': { en: 'the target', nl: 'het doel', de: 'das Ziel', fr: 'la cible', es: 'el destino' },
    'local-host': { en: 'local', nl: 'lokaal', de: 'lokal', fr: 'local', es: 'local' },
  };
  /* i18n-table:end */

  // ---------------------------------------------------------------- i18n
  // One locale per page. The saved choice wins; otherwise the browser language
  // (nl/de/fr/es) picks the starting locale and everything else is English.
  var LOCALE_KEY = 'volundex.' + 'lang';
  var LOCALES = ['en', 'nl', 'de', 'fr', 'es'];
  var locale = 'en';

  function detectLocale() {
    var saved = storeGet(LOCALE_KEY, '');
    if (LOCALES.indexOf(saved) >= 0) return saved;
    var nav = '';
    try { nav = String((navigator.languages && navigator.languages[0]) || navigator.language || 'en'); } catch (e) { nav = 'en'; }
    var base = nav.toLowerCase().split(/[-_]/)[0];
    return LOCALES.indexOf(base) >= 0 ? base : 'en';
  }

  // Look up a chrome string in the active locale. Missing locale values fall
  // back to the English source, then to the caller's text, so a partial table
  // can never blank a control.
  function xlate(key, fallback) {
    var row = I18N[key];
    if (!row) return fallback === undefined ? key : fallback;
    var v = row[locale];
    if (v === undefined || v === null || v === '') v = row.en;
    if (v === undefined || v === null) return fallback === undefined ? key : fallback;
    return v;
  }
  function xlatef(key, vals, fallback) {
    var s = xlate(key, fallback);
    if (!vals) return s;
    // {0} is the value, {0|file|files} the word that goes with it. French
    // counts none as one.
    return String(s).replace(/\{(\d+)(?:\|([^|}]*)\|([^}]*))?\}/g, function (m, i, one, many) {
      var v = vals[+i];
      if (many !== undefined) {
        var n = String(v === undefined || v === null ? '' : v).replace(/\D/g, '');
        return n === '1' || (n === '0' && locale === 'fr') ? one : many;
      }
      return v === undefined || v === null ? m : String(v);
    });
  }

  // Dynamic title attributes route through the string table as well; the
  // functions that own them re-run on a language switch (refreshChrome), so
  // these titles never fall back to English behind the user's back. Static
  // markup uses data-i18n-title instead.
  function xlateTitle(node, key, fallback) {
    if (node) node.title = xlate(key, fallback);
  }
  function xlateTitlef(node, key, vals, fallback) {
    if (node) node.title = xlatef(key, vals, fallback);
  }

  // Translate the static markup once and on every language switch: data-i18n
  // sets text, data-i18n-aria sets aria-label, data-i18n-title sets title and
  // data-i18n-ph sets placeholder. Scripts that write their own text use
  // xlate()/xlatef() at the write site.
  function applyI18n() {
    document.documentElement.setAttribute('lang', locale);
    var i, nodes = document.querySelectorAll('[data-i18n]');
    for (i = 0; i < nodes.length; i++) nodes[i].textContent = xlate(nodes[i].getAttribute('data-i18n'), nodes[i].textContent);
    nodes = document.querySelectorAll('[data-i18n-aria]');
    for (i = 0; i < nodes.length; i++) nodes[i].setAttribute('aria-label', xlate(nodes[i].getAttribute('data-i18n-aria'), nodes[i].getAttribute('aria-label') || ''));
    nodes = document.querySelectorAll('[data-i18n-title]');
    for (i = 0; i < nodes.length; i++) nodes[i].setAttribute('title', xlate(nodes[i].getAttribute('data-i18n-title'), nodes[i].getAttribute('title') || ''));
    nodes = document.querySelectorAll('[data-i18n-ph]');
    for (i = 0; i < nodes.length; i++) nodes[i].setAttribute('placeholder', xlate(nodes[i].getAttribute('data-i18n-ph'), nodes[i].getAttribute('placeholder') || ''));
    var sel = $('lang-select');
    if (sel && sel.value !== locale) sel.value = locale;
    renderCore();
    renderDrives();
  }

  // ---------------------------------------------------------------- helpers
  function $(id) { return document.getElementById(id); }

  function el(tag, cls, text) {
    var n = document.createElement(tag);
    if (cls) n.className = cls;
    if (text !== undefined && text !== null) n.textContent = String(text);
    return n;
  }

  function setTxt(node, value) {
    if (!node) return;
    var v = value === undefined || value === null ? '' : String(value);
    if (node._v !== v) { node._v = v; node.textContent = v; }
  }

  // Pane footers are flex rows (they may carry a "load more" button), so the
  // text lives in its own span: only then does ellipsis work and the title can
  // hold the full sentence.
  function setFoot(foot, text) {
    if (!foot) return null;
    foot.textContent = '';
    var t = el('span', 'ft-text', text);
    foot.appendChild(t);
    foot.title = text || '';
    return t;
  }

  function esc(s) {
    return String(s === undefined || s === null ? '' : s)
      .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
      .replace(/"/g, '&quot;').replace(/'/g, '&#39;');
  }

  function fmtBytes(n) {
    if (n === undefined || n === null || isNaN(n)) return '—';
    if (n < 0) n = 0;
    if (n < 1024) return Math.round(n) + ' B';
    var units = ['KiB', 'MiB', 'GiB', 'TiB', 'PiB'], i = -1, v = n;
    do { v /= 1024; i++; } while (v >= 1024 && i < units.length - 1);
    var d = v >= 100 ? 0 : v >= 10 ? 1 : 2;
    return v.toFixed(d) + ' ' + units[i];
  }

  // Locale-aware number and date formatting. The formatters are cached per
  // locale and rebuilt when the language switch changes `locale`; a browser
  // without Intl falls back to a plain en-US grouping instead of throwing.
  var fmtCache = { loc: null, int: null, dec: null, date: null, full: null };
  function ensureFmt() {
    if (fmtCache.loc === locale && fmtCache.int) return fmtCache;
    var tag = LOCALES.indexOf(locale) >= 0 ? locale : 'en-US';
    try { fmtCache.int = new Intl.NumberFormat(tag); } catch (e) { fmtCache.int = null; }
    try { fmtCache.dec = new Intl.NumberFormat(tag, { minimumFractionDigits: 2, maximumFractionDigits: 2 }); } catch (e) { fmtCache.dec = null; }
    try { fmtCache.date = new Intl.DateTimeFormat(tag, { dateStyle: 'short', timeStyle: 'short' }); } catch (e) { fmtCache.date = null; }
    try { fmtCache.full = new Intl.DateTimeFormat(tag, { dateStyle: 'full', timeStyle: 'medium' }); } catch (e) { fmtCache.full = null; }
    if (!fmtCache.int) fmtCache.int = { format: function (n) { return String(n).replace(/\B(?=(\d{3})+(?!\d))/g, ','); } };
    if (!fmtCache.dec) fmtCache.dec = { format: function (n) { return Number(n).toFixed(2); } };
    fmtCache.loc = locale;
    return fmtCache;
  }
  function decimalSep() {
    return (locale === 'nl' || locale === 'de' || locale === 'fr' || locale === 'es') ? ',' : '.';
  }

  function fmtInt(n) {
    if (n === undefined || n === null || isNaN(n)) return '—';
    return ensureFmt().int.format(Math.round(n));
  }

  function fmtPct(v) {
    if (v === undefined || v === null || isNaN(v)) return '—';
    if (v > 0 && v < 0.01) return '<0.01%';
    if (v >= 10) return v.toFixed(1) + '%';
    return v.toFixed(2) + '%';
  }

  function pad2(n) { return n < 10 ? '0' + n : String(n); }

  function fmtDate(unix) {
    if (!unix) return '—';
    var d = new Date(unix * 1000);
    if (isNaN(d.getTime())) return '—';
    var f = ensureFmt();
    if (f.date) { try { return f.date.format(d); } catch (e) {} }
    return d.getFullYear() + '-' + pad2(d.getMonth() + 1) + '-' + pad2(d.getDate()) +
      ' ' + pad2(d.getHours()) + ':' + pad2(d.getMinutes());
  }

  // Richer locale-aware timestamp for cell/row tooltips (replaces the English
  // Date#toString() that used to sit in the titles).
  function fmtDateFull(unix) {
    if (!unix) return '—';
    var d = new Date(unix * 1000);
    if (isNaN(d.getTime())) return '—';
    var f = ensureFmt();
    if (f.full) { try { return f.full.format(d); } catch (e) {} }
    return fmtDate(unix);
  }

  function fmtDur(s) {
    if (s === undefined || s === null || isNaN(s)) return '—';
    if (s > 0 && s < 0.005) return '< 0.01 s';
    if (s < 60) return s.toFixed(2) + ' s';
    s = Math.round(s);   // first, or 119.7 becomes "1m 60s"
    if (s < 3600) return Math.floor(s / 60) + 'm ' + pad2(s % 60) + 's';
    return Math.floor(s / 3600) + 'h ' + pad2(Math.floor((s % 3600) / 60)) + 'm';
  }

  function engineName(v) {
    if (!v) return '—';
    if (v === 'mft') return 'MFT';
    if (v === 'walk') return 'Walk';
    if (v === 'auto') return 'Auto';
    return v;
  }

  // Accepts both '.' and ',' as the decimal separator and strips grouping
  // spaces (incl. NNBSP/thin/NBSP) and thousands separators, so '1,5 G',
  // '1.5 G' and '1.234,5 M' all parse. When both separators occur the last
  // one is the decimal mark; a single separator is decimal unless the locale
  // says otherwise and it looks like a 3-digit grouping.
  function parseSize(str) {
    var s = String(str === undefined || str === null ? '' : str).trim().toLowerCase();
    if (!s) return 0;
    s = s.replace(/[\s\u00a0\u202f\u2009\u2007\u2008]/g, '');
    var m = s.match(/^(\d[\d.,]*)([kmgtp]?)i?b?$/);
    if (!m) return 0;
    var mult = { '': 1, k: 1024, m: 1048576, g: 1073741824, t: 1099511627776, p: 1125899906842624 }[m[2] || ''];
    var num = m[1];
    var lastC = num.lastIndexOf(','), lastD = num.lastIndexOf('.');
    var decPos = -1;
    if (lastC >= 0 && lastD >= 0) {
      decPos = Math.max(lastC, lastD);
    } else if (lastC >= 0 || lastD >= 0) {
      var sep = lastC >= 0 ? ',' : '.';
      var pos = lastC >= 0 ? lastC : lastD;
      var count = num.split(sep).length - 1;
      if (count === 1) {
        var before = num.slice(0, pos), after = num.slice(pos + 1);
        if (sep === decimalSep() || after.length !== 3 || before.length > 3) decPos = pos;
      }
    }
    if (decPos >= 0) num = num.slice(0, decPos).replace(/[.,]/g, '') + '.' + num.slice(decPos + 1);
    else num = num.replace(/[.,]/g, '');
    return Math.floor((parseFloat(num) || 0) * (mult || 1));
  }

  function clamp(v, lo, hi) { return v < lo ? lo : v > hi ? hi : v; }

  // ------------------------------------------------------- colour + motion
  // The treemap labels are painted on generated tile colours, so "muted text
  // meets AA" has to hold for the canvas too, not just the CSS. These helpers
  // convert the tokens the stylesheet exposes into relative luminance and let
  // the renderer nudge a tile darker (dark theme) or lighter (light theme)
  // until its ink clears 4.8:1.
  function parseCssColor(str) {
    var s = String(str || '').trim();
    var m = s.match(/^#([0-9a-f]{3}|[0-9a-f]{6})$/i);
    if (m) {
      var h = m[1];
      if (h.length === 3) h = h.charAt(0) + h.charAt(0) + h.charAt(1) + h.charAt(1) + h.charAt(2) + h.charAt(2);
      return { r: parseInt(h.slice(0, 2), 16), g: parseInt(h.slice(2, 4), 16), b: parseInt(h.slice(4, 6), 16), a: 1 };
    }
    m = s.match(/^rgba?\(([^)]+)\)$/i);
    if (m) {
      var p = m[1].split(',').map(function (x) { return parseFloat(x); });
      return { r: p[0], g: p[1], b: p[2], a: p.length > 3 ? p[3] : 1 };
    }
    return { r: 0, g: 0, b: 0, a: 1 };
  }

  function hslToRgb(h, s, l) {
    h = ((h % 360) + 360) % 360 / 360;
    var q = l < 0.5 ? l * (1 + s) : l + s - l * s;
    var p = 2 * l - q;
    function f(t) {
      t = (t + 1) % 1;
      if (t < 1 / 6) return p + (q - p) * 6 * t;
      if (t < 1 / 2) return q;
      if (t < 2 / 3) return p + (q - p) * (2 / 3 - t) * 6;
      return p;
    }
    return { r: f(h + 1 / 3) * 255, g: f(h) * 255, b: f(h - 1 / 3) * 255 };
  }

  function srgbChannel(v) {
    v /= 255;
    return v <= 0.04045 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4);
  }

  function relLum(c) {
    return 0.2126 * srgbChannel(c.r) + 0.7152 * srgbChannel(c.g) + 0.0722 * srgbChannel(c.b);
  }

  function contrastOf(a, b) {
    var l1 = relLum(a), l2 = relLum(b);
    return (Math.max(l1, l2) + 0.05) / (Math.min(l1, l2) + 0.05);
  }

  function reducedMotion() {
    return !!(window.matchMedia && window.matchMedia('(prefers-reduced-motion: reduce)').matches);
  }


  function debounce(fn, ms) {
    var t = 0;
    return function () {
      var args = arguments;
      clearTimeout(t);
      t = setTimeout(function () { fn.apply(null, args); }, ms);
    };
  }

  function storeGet(k, def) {
    try { var v = localStorage.getItem(k); return v === null ? def : v; } catch (e) { return def; }
  }
  function storeSet(k, v) {
    try { localStorage.setItem(k, String(v)); } catch (e) {}
    savePrefsLater();
  }

  // localStorage belongs to one port and the app gets a new one on every start,
  // so the server keeps a copy. An empty slot in the page means it does not
  // (a plain `volundex serve`), and then nothing is sent.
  var prefsMeta = document.querySelector('meta[name="volundex-ui"]');
  var prefsOn = !!(prefsMeta && prefsMeta.content);
  var prefsTimer = 0, prefsSent = prefsOn ? prefsMeta.content : '';
  function prefsBody() {
    var all = {};
    try {
      Object.keys(localStorage).sort().forEach(function (k) {
        if (k.indexOf('volundex.') === 0) all[k] = localStorage.getItem(k);
      });
    } catch (e) {}
    return JSON.stringify(all);
  }
  function savePrefsLater() {
    if (!prefsOn) return;
    clearTimeout(prefsTimer);
    prefsTimer = setTimeout(function () { savePrefs(false); }, 400);
  }
  function savePrefs(leaving) {
    clearTimeout(prefsTimer);
    if (!prefsOn) return;
    var body = prefsBody();
    if (body === prefsSent) return;
    prefsSent = body;
    postQuiet('/ui', body, leaving);
  }

  // Fire-and-forget POST. A closing window cannot wait for an answer; a beacon
  // is handed to the browser and leaves even when the page is already gone.
  function postQuiet(path, body, leaving) {
    if (leaving && navigator.sendBeacon) {
      try {
        if (navigator.sendBeacon(API + path, new Blob([body], { type: 'application/json' }))) return;
      } catch (e) {}
    }
    try {
      fetch(API + path, {
        method: 'POST', body: body, keepalive: !!leaving, credentials: 'same-origin',
        headers: { 'Content-Type': 'application/json' }
      }).catch(function () {});
    } catch (e) {}
  }

  // The app has no console to close: it ends when its last window has gone, so
  // every window says when it opens, is suspended and closes.
  var windowId = '';
  function tellWindow(state, leaving) {
    if (!windowId) return;
    // The session cookie may be gone by the time the last window closes, so the
    // goodbye carries a key that is good for nothing else.
    if (state === 'closed') postQuiet('/window/closed?id=' + windowId + '&key=' + encodeURIComponent(windowKey), '{}', leaving);
    else postQuiet('/window', JSON.stringify({ id: windowId, state: state }), leaving);
  }
  var windowKey = '';
  function startWindowBeat(key) {
    if (windowId) return;
    windowKey = key || '';
    var r = new Uint8Array(12);
    (window.crypto || window.msCrypto).getRandomValues(r);
    windowId = Array.prototype.map.call(r, function (b) { return ('0' + b.toString(16)).slice(-2); }).join('');
    tellWindow('open');
    setInterval(function () { tellWindow('open'); }, 30000);
    window.addEventListener('pagehide', function () { tellWindow('closed', true); });
    window.addEventListener('pageshow', function (e) { if (e.persisted) tellWindow('open'); });
    document.addEventListener('freeze', function () { tellWindow('frozen', true); });
    document.addEventListener('resume', function () { tellWindow('open'); });
    document.addEventListener('visibilitychange', function () { if (!document.hidden) tellWindow('open'); });
  }

  // Layout drags fire at pointer rate; coalesce the localStorage writes.
  var storeQueue = {}, storeTimer = 0;
  function storeLater(k, v) {
    storeQueue[k] = String(v);
    clearTimeout(storeTimer);
    storeTimer = setTimeout(flushStore, 250);
  }
  function flushStore() {
    Object.keys(storeQueue).forEach(function (k) { storeSet(k, storeQueue[k]); });
    storeQueue = {};
    storeTimer = 0;
  }

  function toast(msg, kind) {
    var box = $('toasts');
    if (!box) return;
    var t = el('div', 'toast' + (kind ? ' ' + kind : ''), msg);
    if (window.matchMedia('(max-width: 665px)').matches) box.replaceChildren(t);
    else box.appendChild(t);
    setTimeout(function () {
      if (!t.isConnected) return;
      t.classList.add('leaving');
      setTimeout(function () { if (t.parentNode) t.parentNode.removeChild(t); }, 200);
    }, 3600);
  }

  // A question in the app's own style. The pop-up of the browser would carry the
  // address of the local service as its title. Escape and a click beside the box
  // mean no, and no is what has the focus.
  function askConfirm(msg, yes, no, run) {
    var d = el('dialog', 'ask'), text = el('p', 'ask-text', msg), bar = el('div', 'ask-bar');
    text.id = 'ask-text';
    d.setAttribute('role', 'alertdialog');
    d.setAttribute('aria-labelledby', 'ask-text');
    var n = el('button', 'btn', no), y = el('button', 'btn primary', yes);
    n.type = y.type = 'button';
    n.addEventListener('click', function () { d.close(); });
    y.addEventListener('click', function () { d.close(); run(); });
    d.addEventListener('click', function (ev) { if (ev.target === d) d.close(); });
    d.addEventListener('close', function () { d.remove(); });
    bar.appendChild(n);
    bar.appendChild(y);
    d.appendChild(text);
    d.appendChild(bar);
    document.body.appendChild(d);
    d.showModal();
    n.focus();
  }

  // Persistent inline validation message for a field (never only a 3.6 s
  // toast): sets aria-invalid + aria-describedby on the input and renders a
  // role=alert element with the message. Call with msg '' to clear both.
  function setFieldError(input, errId, msg, anchor, tag) {
    if (!input) return null;
    var box = $(errId);
    if (!box) {
      box = el('span', 'field-err');
      box.id = errId;
      box.setAttribute('role', 'alert');
      layout(box).color = 'var(--err, #c0392b)';
      layout(box).fontSize = '11px';
      layout(box).marginLeft = 'var(--space-2)';
      box.hidden = true;
      var host = anchor && anchor.parentNode ? anchor.parentNode
        : (input.parentNode && input.parentNode.parentNode ? input.parentNode.parentNode : input.parentNode);
      if (host && anchor && anchor.nextSibling) host.insertBefore(box, anchor.nextSibling);
      else if (host) host.appendChild(box);
    }
    if (msg) {
      // A render function keeps a locale-dependent message re-translatable
      // when the language switch runs refreshFieldErrors.
      var render = typeof msg === 'function' ? msg : function () { return msg; };
      var shown = render();
      box._render = render;
      box.textContent = shown === undefined || shown === null ? '' : shown;
      box.hidden = false;
      input.setAttribute('aria-invalid', 'true');
      input.setAttribute('aria-describedby', errId);
      if (tag) input.classList.add('bad');
    } else {
      box._render = null;
      box.textContent = '';
      box.hidden = true;
      input.removeAttribute('aria-invalid');
      input.removeAttribute('aria-describedby');
      if (tag) input.classList.remove('bad');
    }
    return box;
  }

  // Re-run every visible inline validation message through its stored render
  // function after a language switch.
  function refreshFieldErrors() {
    var boxes = document.querySelectorAll('.field-err');
    for (var i = 0; i < boxes.length; i++) {
      var b = boxes[i];
      if (!b._render || b.hidden) continue;
      var v = b._render();
      b.textContent = v === undefined || v === null ? '' : String(v);
    }
  }

  function copyText(text, okMsg, badMsg) {
    if (!text) return;
    function done() { toast(okMsg || xlate('toast-copied', 'Copied to clipboard'), 'ok'); }
    function fallback() {
      var ta = document.createElement('textarea');
      ta.value = text;
      ta.setAttribute('readonly', 'readonly');
      layout(ta).position = 'fixed';
      layout(ta).left = '-9999px';
      document.body.appendChild(ta);
      ta.select();
      var ok = false;
      try { ok = document.execCommand('copy'); } catch (e) { ok = false; }
      document.body.removeChild(ta);
      if (ok) done(); else toast(badMsg || xlate('toast-copy-manual', 'Could not copy — select the path manually'), 'bad');
    }
    if (navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(text).then(done, fallback);
    } else {
      fallback();
    }
  }

  // ------------------------------------------------------------- clipboard
  // The contents table copies as TSV: one column per field,
  // raw byte counts (not "11.8 GiB") so a spreadsheet can sum
  // them, and a local "YYYY-MM-DD HH:MM" timestamp. Ctrl+C copies the
  // selection; the Copy button copies every row the view is showing.
  var TSV_HEADER = ['Path', 'Size', 'Allocated', 'Files', 'Folders', 'Modified'];

  function tsvCell(v) {
    if (v === undefined || v === null) return '';
    var s = String(v);
    // Tabs and newlines would shift a column; a quote keeps the cell intact
    // for the spreadsheet that reads it back.
    if (/[\t\r\n"]/.test(s)) s = '"' + s.replace(/"/g, '""') + '"';
    return s;
  }

  function tsvForRows(items) {
    var lines = [TSV_HEADER.join('\t')];
    for (var i = 0; i < items.length; i++) {
      var it = items[i];
      if (!it) continue;
      var alloc = (it.alloc === undefined || it.alloc === null) ? '' : it.alloc;
      lines.push([
        tsvCell(rowPathOf(it)),
        tsvCell(it.size),
        tsvCell(alloc),
        tsvCell(it.is_dir ? it.files : ''),
        tsvCell(it.is_dir ? it.dirs : ''),
        tsvCell(fmtDate(it.mtime))
      ].join('\t'));
    }
    return lines.join('\r\n');
  }

  function copyRows(items, what) {
    var rows = (items || []).filter(Boolean);
    if (!rows.length) { toast(xlate('toast-nothing-copy', 'Nothing to copy — the view has no rows'), 'bad'); return 0; }
    var whatTxt = what === 'the selection' ? xlate('what-selection', 'the selection')
      : what === 'this view' ? xlate('what-view', 'this view') : (what || '');
    var countTxt = fmtInt(rows.length) + (rows.length === 1 ? ' ' + xlate('row-one', 'row') : ' ' + xlate('row-many', 'rows'));
    copyText(tsvForRows(rows),
      whatTxt ? xlatef('toast-copied-rows-from', [countTxt, whatTxt], '{0} copied as TSV from {1}')
              : xlatef('toast-copied-rows', [countTxt], '{0} copied as TSV'),
      xlate('toast-copy-unavailable', 'Could not copy — the clipboard is unavailable'));
    return rows.length;
  }

  function copySelection() {
    var row = S.rowSel;
    if (!row) return 0;
    var n = copyRows([row], 'the selection');
    if (n) flashCopyBtn();
    return n;
  }

  function copyView() {
    var n = copyRows(S.view.items, 'this view');
    if (n) flashCopyBtn();
    return n;
  }

  var copyFlash = 0;
  function flashCopyBtn() {
    var b = $('ct-copy');
    if (!b) return;
    b.classList.add('flash');
    b.textContent = xlate('copied-btn', 'Copied');
    clearTimeout(copyFlash);
    copyFlash = setTimeout(function () {
      b.classList.remove('flash');
      b.textContent = xlate('copy-btn', 'Copy');
    }, 1400);
  }

  function joinPath(base, name) {
    if (!base) return name || '';
    if (!name) return base;
    var last = base.charAt(base.length - 1);
    return last === '\\' || last === '/' ? base + name : base + '\\' + name;
  }

  function closeTo(root, p) {
    if (!p || !root) return p;
    if (p === root) return '';
    if (p.indexOf(root) === 0) {
      var rest = p.slice(root.length);
      if (rest.charAt(0) === '\\' || rest.charAt(0) === '/') rest = rest.slice(1);
      return rest;
    }
    return p;
  }

  // ------------------------------------------------------------------- http
  // Every failure carries a one-line fix hint, so a bare "HTTP 401" never
  // reaches the screen without its remedy next to it.
  function httpHint(status) {
    switch (status) {
      case 400: return xlate('http-400', 'check the value you entered (path, size or query) and try again');
      case 401: return xlate('http-401', 'not signed in — enter the access token or start Volundex again');
      case 403: return xlate('http-403', 'the page origin was refused — open the UI through the http://127.0.0.1 link from `volundex serve`, not localhost or a different port');
      case 404: return xlate('http-404', 'that scan or view is gone — start a new scan or pick another one from the Scans list');
      case 409: return xlate('http-409', 'the service refused that because of a conflict — stop the running scan first');
      case 500: return xlate('http-500', 'the service hit an internal error — check the terminal running `volundex serve`');
      case 503: return xlate('http-503', 'the service is busy — wait a moment and retry');
      default: return '';
    }
  }
  // Compose a failure sentence from the live locale. apiFetch records the raw
  // server detail and the status so the fix hint (and, for network failures,
  // the timeout/unreachable sentence) can be re-translated after a language
  // switch instead of staying in the locale that saw the error.
  function scanFailureText(scan) {
    if (scan.state === 'cancelled') return xlate('scan-cancelled', 'Scan cancelled.');
    return scan.error ? friendlyError({ detail: scan.error, status: 400 })
      : xlate('scan-failed', 'Scan failed.');
  }

  function friendlyError(e) {
    if (!e) return xlate('err-unknown', 'Unknown error');
    if (e.detail !== undefined && e.detail !== null && e.status) {
      if (/^target does not exist(?:$|:)/i.test(e.detail))
        return xlate('err-missing-target', 'Folder or file not found. Check the path and try again.');
      // Run 26: a protected scan root fails with the walker's own sentence
      // ("cannot read scan root: access denied (Windows error 5): <path>");
      // the raw diagnostic stays in the server log, the page says it in the
      // reader's language.
      if (/^cannot read scan root:\s*access denied/i.test(e.detail))
        return xlate('err-access-denied', 'Access denied reading this folder. Run Volundex as administrator or choose a folder you can read.');
      var hint = httpHint(e.status);
      return e.detail + (hint ? ' — ' + hint : '');
    }
    if (e.status === 0 && e.net === 'timeout') {
      return xlate('err-timeout', 'request timed out — is `volundex serve` still running?');
    }
    if (e.status === 0 && e.net === 'unreachable') {
      return xlate('err-unreachable', 'cannot reach the local service — start it with `volundex serve`');
    }
    // apiFetch already folds the fix hint into the message.
    return e.message || xlate('err-request-failed', 'Request failed');
  }

  function apiFetch(path, opts) {
    opts = opts || {};
    var ctrl = null, timer = 0;
    var init = { method: opts.method || 'GET', cache: 'no-store', credentials: 'same-origin' };
    if (opts.body !== undefined) {
      init.headers = { 'Content-Type': 'application/json' };
      init.body = JSON.stringify(opts.body);
    }
    if (window.AbortController && opts.timeout !== 0) {
      ctrl = new AbortController();
      init.signal = ctrl.signal;
      timer = setTimeout(function () { try { ctrl.abort(); } catch (e) {} }, opts.timeout || 20000);
    }
    return fetch(path, init).then(function (res) {
      if (timer) clearTimeout(timer);
      return res.text().then(function (txt) {
        var data = null;
        if (txt) { try { data = JSON.parse(txt); } catch (e) { data = null; } }
        if (!res.ok) {
          var hint = httpHint(res.status);
          var msg = (data && data.error) ? data.error : ('HTTP ' + res.status);
          var err = new Error(hint ? msg + ' — ' + hint : msg);
          err.detail = msg;
          err.status = res.status;
          err.hint = hint;
          // The very first failure is usually the token: make that banner
          // unmistakable instead of a generic offline note.
          if (res.status === 401 && !S.token401Shown) {
            S.token401Shown = true;
            err.token = true;
          }
          throw err;
        }
        return data;
      });
    }, function (err) {
      if (timer) clearTimeout(timer);
      setConn('bad', 'offline');
      var timedOut = !!(err && err.name === 'AbortError');
      var e2 = new Error(timedOut
        ? xlate('err-timeout', 'request timed out — is `volundex serve` still running?')
        : xlate('err-unreachable', 'cannot reach the local service — start it with `volundex serve`'));
      e2.status = 0;
      e2.net = timedOut ? 'timeout' : 'unreachable';
      throw e2;
    });
  }

  function apiGet(path, opts) { return apiFetch(API + path, opts); }
  function apiSend(method, path, body) {
    return apiFetch(API + path, { method: method, body: body === undefined ? {} : body });
  }

  // ------------------------------------------------------------------ state
  var S = {
    meta: null,
    shortcuts: true,
    conn: null,
    scanId: null,
    scan: null,
    gen: 0,
    ready: false,
    root: null,
    rootSize: 0,
    focus: null,
    treeSel: -1,
    rowSel: null,
    rowSelId: -1,
    expanded: {},
    children: {},
    byId: {},
    parentOf: {},
    hasOwner: false,
    wantOwner: false,    // the Owners view (or the Owner column) asked for owners
    mode: 'children',
    sort: { key: 'size', order: 'desc' },
    view: { items: [], rawCount: 0 },
    // Client-side view filters. They are applied to the rendered rows, so the
    // virtual list and aria-rowcount keep describing exactly what is on screen.
    filters: { group: '', hideEmpty: false, minSize: 0 },
    price: 0,            // currency per GB for the cost estimate, 0 = off
    currency: '$',
    groups: [],          // file-type buckets: [{key,label,swatch,exts:[]}]
    extGroup: {},        // '.jpg' -> 'images'
    ageBounds: [30, 365, 1095, 1825],   // days, ascending
    search: null,
    flat: null,
    grep: null,
    tm: null,
    tmId: -1,
    tmRoot: -1,          // folder the treemap is currently rooted at (drill state)
    tmMode: 'rings',     // 'rings' | 'flat' | 'iso' | 'cushion' | 'pie' — persisted
    searchHist: [],      // [{q, ts}] — newest first, capped at SEARCH_HIST_MAX
    searchPins: [],      // [{q, ts}] — pinned favourites, survive reload
    fhOpen: false,
    fhItems: [],
    multiSort: { key: 'size', order: 'desc' },
    tmCache: {},
    tmTop: [],
    tmHover: null,
    tmPick: -1,
    tmSelected: -1,
    tmPending: false,
    tmSizeTries: 0,
    loadPhase: false,    // determinate "building the view" bar after a scan
    loadVisible: false,
    loadStep: 0,
    loadTotal: 3,
    loadTimer: 0,
    loadGuard: 0,
    dockMeta: {},        // footer text per dock tab, so switching tabs is honest
    dockTab: 'extensions',
    dockData: {},
    // Read-only History / Schedules panel (UX review P1-6): independent of the
    // active scan, with its own loading/loaded/error state per list.
    hs: {
      sched: { list: [], error: '', loading: false, loaded: false },
      hist: { list: [], error: '', loading: false, loaded: false }
    },
    recent: [],
    tabs: [],           // open scan tabs: [{id, path, name, state}] — ids/names only
    scanNotified: {},   // scan id -> last terminal state already toasted
    colW: {},
    colDrop: {},   // columns that do not fit right now, see fitCols()
    colFit: {},
    colSig: '',
    // Display-only options. None of them filters the row set, so the virtual
    // list and aria-rowcount keep describing exactly what is on screen.
    hl: { big: true, compress: true, longPath: true, threshold: 1073741824, text: '1 GiB' },
    colVis: {},          // column key -> false when hidden; absent means shown
    // Interface complexity (persisted) and the options the running scan was
    // started with, so Expert can report engine/threads honestly.
    complexity: 'normal',
    reqEngine: '',
    reqThreads: 0,
    delta: { on: false, busy: false, ready: false, kind: 'none', map: null, label: '', ts: 0, rootFrom: 0, rootTo: 0 },
    expandJob: null,
    timer: 0,
    pollToken: 0,
    focusTimer: 0,
    findTimer: 0
  };

  // ------------------------------------------------------------ virtual list
  function VirtualList(opts) {
    this.scroll = opts.scroll;
    this.canvas = opts.canvas;
    this.host = opts.host;
    this.rowH = opts.rowH;
    this.create = opts.create;
    this.fill = opts.fill;
    this.items = [];
    this.els = new Map();
    this.pool = [];
    this.pending = false;
    this.viewH = 0;
    var self = this;
    this.scroll.addEventListener('scroll', function () { self.schedule(); }, { passive: true });
    if (window.ResizeObserver) {
      this._ro = new ResizeObserver(function () {
        self.viewH = self.scroll.clientHeight;
        self.schedule();
      });
      this._ro.observe(this.scroll);
    }
    this.viewH = this.scroll.clientHeight;
  }

  VirtualList.prototype.setRowHeight = function (h) {
    if (this.rowH === h) return;
    this.rowH = h;
    this.reset();
  };

  VirtualList.prototype.reset = function () {
    this.host.textContent = '';
    this.els.clear();
    this.pool = [];
    this.schedule();
  };

  VirtualList.prototype.setItems = function (items) {
    this.items = items || [];
    var h = (this.items.length * this.rowH) + 'px';
    layout(this.canvas).height = h;
    // The rows themselves are absolutely positioned, so give the host a real
    // height as well: it makes the rendered list measurable and keeps any
    // future hit-testing honest about how many rows exist.
    layout(this.host).height = h;
    this.schedule();
  };

  VirtualList.prototype.schedule = function () {
    if (this.pending) return;
    this.pending = true;
    var self = this;
    requestAnimationFrame(function () {
      self.pending = false;
      self.render();
    });
  };

  VirtualList.prototype.render = function () {
    var n = this.items.length;
    var rowH = this.rowH;
    var vh = this.viewH || this.scroll.clientHeight || 200;
    var top = this.scroll.scrollTop;
    var first = Math.max(0, Math.floor(top / rowH) - 3);
    var last = Math.min(n, first + Math.ceil(vh / rowH) + 7);
    var self = this;

    this.els.forEach(function (node, idx) {
      if (idx < first || idx >= last) {
        layout(node).display = 'none';
        self.els.delete(idx);
        self.pool.push(node);
      }
    });

    for (var i = first; i < last; i++) {
      var node = this.els.get(i);
      if (!node) {
        node = this.pool.pop() || this.create();
        layout(node).display = '';
        layout(node).top = (i * rowH) + 'px';
        this.host.appendChild(node);
        this.els.set(i, node);
      }
      this.fill(node, this.items[i], i);
    }
  };

  VirtualList.prototype.scrollToIndex = function (idx) {
    if (idx < 0) return;
    var rowH = this.rowH;
    var top = idx * rowH;
    var st = this.scroll.scrollTop;
    var vh = this.scroll.clientHeight;
    if (top < st) this.scroll.scrollTop = top;
    else if (top + rowH > st + vh - 2) this.scroll.scrollTop = top + rowH - vh + 4;
    this.schedule();
  };

  var treeList = null;
  var tableList = null;
  var paneLeftOpen = null;   // effective visibility at the current width
  var paneRightOpen = null;
  var paneLeftPref = null;   // persisted user choice (null = viewport default)
  var paneRightPref = null;
  var dockPref = '';         // '', '0' expanded by the user, '1' collapsed

  // ------------------------------------------------------------- tree rows
  function makeTreeRow() {
    var r = el('div', 'trow');
    r.setAttribute('role', 'row');
    layout(r).position = 'absolute';
    layout(r).left = '0';
    layout(r).right = '0';

    var name = el('div', 'tc tname');
    name.setAttribute('role', 'gridcell');
    name.setAttribute('aria-colindex', '1');
    var indent = el('span', 'indent');
    var twist = el('span', 'twist');
    var label = el('span', 'tlabel');
    var errMark = el('span', 'badge b-e err-mark', '!');
    errMark.hidden = true;
    name.appendChild(indent);
    name.appendChild(twist);
    name.appendChild(label);
    name.appendChild(errMark);

    var size = el('div', 'tc num');
    size.setAttribute('role', 'gridcell');
    size.setAttribute('aria-colindex', '2');

    var share = el('div', 'tc tshare');
    share.setAttribute('role', 'gridcell');
    share.setAttribute('aria-colindex', '3');
    var bar = el('span', 'bar');
    var fill = el('i');
    bar.appendChild(fill);
    var pct = el('span', 'pctv num');
    share.appendChild(bar);
    share.appendChild(pct);

    r.appendChild(name);
    r.appendChild(size);
    r.appendChild(share);
    r._cells = { indent: indent, twist: twist, label: label, size: size, bar: fill, pct: pct, errMark: errMark };
    return r;
  }

  function fillTreeRow(r, row, idx) {
    var n = row.node;
    r.id = 'tr-' + n.id;
    r.dataset.id = n.id;
    r.dataset.idx = idx;
    var full = pathOfNode(n);
    var nerr = n.errors || 0;
    r.className = 'trow' + (idx % 2 ? ' alt' : '') + (n.id === S.treeSel ? ' sel' : '') +
      (nerr > 0 ? ' has-err' : '') + hlClassFor(n, full);
    r.setAttribute('aria-level', String(row.depth + 1));
    r.setAttribute('aria-rowindex', String(idx + 2));
    r.setAttribute('aria-selected', n.id === S.treeSel ? 'true' : 'false');
    if (n.is_dir) r.setAttribute('aria-expanded', S.expanded[n.id] ? 'true' : 'false');
    else r.removeAttribute('aria-expanded');

    var c = r._cells;
    layout(c.indent).width = (Math.min(row.depth, 16) * 11) + 'px';
    c.twist.className = 'twist' + (S.expanded[n.id] ? ' open' : '');
    setTxt(c.label, n.name || xlate('root-label', '(root)'));
    r.title = nerr > 0 ? full + ' — ' + nodeErrText(nerr) : full;
    c.label.title = r.title;
    renderErrorMark(c.errMark, nerr);
    c.size.title = fmtBytes(n.size);
    c.pct.title = xlate('tip-share-scan', 'Share of the whole scan');

    var total = S.rootSize || 1;
    var pct = total ? (n.size / total) * 100 : 0;
    setTxt(c.size, fmtBytes(n.size));
    setTxt(c.pct, pct > 0 && pct < 0.1 ? '<0.1%' : pct.toFixed(1) + '%');
    var w = Math.max(0, Math.min(100, pct));
    layout(c.bar).width = w.toFixed(2) + '%';
    layout(c.bar).setProperty('--s', w.toFixed(0));
  }

  // ------------------------------------------------------------ table rows
  // Every column is always rendered. A narrow pane scrolls the table
  // horizontally inside #ct-scroll (with the Name column pinned by CSS)
  // instead of silently dropping data columns, because seeing every field is
  // the point of a disk analyser. Two stay conditional: Owner appears only
  // once the API has resolved owners and Est. cost only once a price is set.
  function colReady(c) {
    if (c.need === 'owner') return !!S.hasOwner;
    if (c.need === 'cost') return S.price > 0;
    return true;
  }

  // The user's column choice sits on top of the "worth a slot" test: Name is
  // never offered in the chooser, so it cannot be hidden.
  function colChosen(c) {
    return c.key === 'name' || S.colVis[c.key] !== false;
  }

  function complexRank() {
    var r = COMPLEXITY_RANK[S.complexity];
    return r === undefined ? 1 : r;
  }

  // A column exists only at or above its complexity level. This is the one
  // place the level touches the table: column count, header, row cells and
  // aria-colcount all come from this list.
  function colAtLevel(c) {
    return (c.level === undefined ? 0 : c.level) <= complexRank();
  }

  function wantedCols() {
    return COLS.filter(function (c) { return colAtLevel(c) && colReady(c) && colChosen(c); });
  }
  function visibleCols() {
    return wantedCols().filter(function (c) { return !S.colDrop[c.key]; });
  }

  // Makes the columns fit the pane: first they give up spare width, then the
  // least needed ones go, so that nothing hides behind a scrollbar nobody sees.
  // Someone who set a width by hand is in charge: then the table scrolls.
  var NAME_MIN = 150;
  // The room a heading needs in the language on screen, with its padding and
  // the sort arrow: a column is never narrower than its own name. The date
  // column has to hold a long date in the bold of a large folder as well.
  var headPen = null, headW = {};
  function headWidth(c) {
    var k = locale + '|' + c.key;
    if (headW[k] === undefined) {
      if (!headPen) headPen = document.createElement('canvas').getContext('2d');
      headPen.font = '600 ' + getComputedStyle($('ct-head')).fontSize + ' ' + getComputedStyle($('ct-head')).fontFamily;
      headW[k] = Math.ceil(headPen.measureText(xlate(COL_I18N[c.key] || c.key, c.label)).width) + 30;
      if (c.key === 'mtime') {
        headPen.font = '650 ' + getComputedStyle(document.documentElement).getPropertyValue('--fs-label') + ' ' + getComputedStyle($('ct-head')).fontFamily;
        headW[k] = Math.max(headW[k], Math.ceil(headPen.measureText(fmtDate(new Date(2028, 11, 28, 22, 58).getTime() / 1000)).width) + 24);
      }
    }
    return Math.max(c.min, headW[k]);
  }
  var DROP_ORDER = ['flags', 'attrs', 'cost', 'owner', 'dirs', 'alloc', 'files', 'pct', 'mtime'];
  function fitCols(avail) {
    S.colDrop = {};
    S.colFit = {};
    if (Object.keys(S.colW).length) return;
    var cols = wantedCols().filter(function (c) { return c.key !== 'name'; });
    var room = avail - NAME_MIN;
    var least = cols.reduce(function (s, c) { return s + headWidth(c); }, 0);
    DROP_ORDER.forEach(function (key) {
      var c = cols.filter(function (x) { return x.key === key; })[0];
      if (!c || least <= room) return;
      S.colDrop[key] = true;
      least -= headWidth(c);
      cols.splice(cols.indexOf(c), 1);
    });
    var full = cols.reduce(function (s, c) { return s + Math.max(c.width, headWidth(c)); }, 0);
    var share = full > least ? Math.max(0, Math.min(1, (room - least) / (full - least))) : 1;
    cols.forEach(function (c) { S.colFit[c.key] = Math.floor(headWidth(c) + Math.max(0, c.width - headWidth(c)) * share); });
  }

  function makeTableRow() {
    var r = el('div', 'dt-row');
    r.setAttribute('role', 'row');
    layout(r).position = 'absolute';
    layout(r).left = '0';
    // Width follows the total column width (--tw), not the pane: when the
    // grid is wider than #ct-scroll the row must span every column so the
    // zebra/selection background and hit area stay whole while scrolling.
    layout(r).width = 'var(--tw, 100%)';
    var cells = {};

    visibleCols().forEach(function (col, ci) {
      var td = el('div', 'td ' + col.cls + (col.num ? ' num' : ''));
      td.setAttribute('role', 'gridcell');
      td.setAttribute('aria-colindex', String(ci + 1));
      td.dataset.col = col.key;
      if (col.key === 'name') {
        td.classList.add('td-name', 'pinned');
        var lbl = el('span', 'lbl');
        td.appendChild(lbl);
        // Shown only when the node could not be read; 0 B alone would lie.
        var nameErr = el('span', 'badge b-e err-mark', '!');
        nameErr.hidden = true;
        td.appendChild(nameErr);
        cells.name = lbl;
        cells.nameTd = td;
        cells.errMark = nameErr;
      } else if (col.key === 'pct') {
        td.classList.add('pct');
        var track = el('span', 'pcttrack');
        var fill = el('i');
        track.appendChild(fill);
        var pv = el('span', 'pctv');
        td.appendChild(track);
        td.appendChild(pv);
        cells.pct = pv;
        cells.pctFill = fill;
      } else if (col.key === 'attrs') {
        td.classList.add('attrs');
        var dirTag = el('span', 'attrs-dir', 'dir');
        dirTag.title = xlate('tip-folder', 'Folder');
        dirTag.hidden = true;
        td.appendChild(dirTag);
        var badges = {};
        [['c', NF_COMPRESSED, 'flag-compressed', 'Compressed'], ['s', NF_SPARSE, 'flag-sparse', 'Sparse'], ['h', NF_HIDDEN, 'flag-hidden', 'Hidden']].forEach(function (b) {
          var bd = el('span', 'badge b-' + b[0], b[0].toUpperCase());
          bd.title = xlate(b[2], b[3]);
          bd.hidden = true;
          td.appendChild(bd);
          badges[b[0]] = bd;
        });
        var none = el('span', 'attrs-none', '—');
        none.title = xlate('tip-no-attrs', 'No compressed, sparse or hidden attribute');
        td.appendChild(none);
        cells.badges = badges;
        cells.attrsNone = none;
        cells.attrsDir = dirTag;
        cells.attrsTd = td;
      } else {
        td.textContent = '';
        cells[col.key] = td;
      }
      r.appendChild(td);
    });

    r._cells = cells;
    return r;
  }

  function fillTableRow(r, item, idx) {
    r.id = 'ctr-' + item.id;
    r.dataset.id = item.id;
    r.dataset.idx = idx;
    var rowPath = rowPathOf(item);
    var rowErrs = item.errors || 0;
    r.className = 'dt-row' + (idx % 2 ? ' alt' : '') +
      (item.id === S.rowSelId ? ' sel' : '') +
      (item.is_dir ? ' is-dir' : '') +
      (rowErrs > 0 ? ' has-err' : '') +
      hlClassFor(item, rowPath);
    r.setAttribute('aria-rowindex', String(idx + 2));
    r.setAttribute('aria-selected', item.id === S.rowSelId ? 'true' : 'false');
    r.title = rowErrs > 0 ? rowPath + ' — ' + nodeErrText(rowErrs) : rowPath;

    var c = r._cells;
    var label = item._disp || item.name || '';
    setTxt(c.name, label);
    c.nameTd.classList.toggle('dir', !!item.is_dir);
    renderErrorMark(c.errMark, rowErrs);

    // Size is either the absolute value or the change since the reference
    // scan. Everything else in the row keeps describing the current scan.
    paintSizeCell(c.size, item);
    setTxt(c.alloc, item.alloc === undefined ? '—' : fmtBytes(item.alloc));
    if (c.cost) {
      var cbytes = item.alloc !== undefined && item.alloc !== null ? item.alloc : item.size;
      if (S.price > 0 && cbytes !== undefined && cbytes !== null) {
        var cv = costOf(cbytes);
        setTxt(c.cost, fmtMoney(cv));
        c.cost.title = xlatef('tip-cost-estimate', [fmtInt(cbytes), fmtMoney(S.price), fmtMoney(cv)],
          'Estimate — {0} allocated bytes × {1}/GB (1 GB = 10⁹ bytes) = {2}. Not a bill.');
      } else {
        setTxt(c.cost, '—');
        c.cost.title = xlate('tip-cost-set-price', 'Set a price per GB in the toolbar to estimate cost');
      }
    }
    setTxt(c.files, item.is_dir ? fmtInt(item.files) : '—');
    setTxt(c.dirs, item.is_dir ? fmtInt(item.dirs) : '—');
    setTxt(c.mtime, fmtDate(item.mtime));
    setTxt(c.owner, item.owner ? item.owner : '—');

    // Every cell can truncate; each one carries its full value as a title so
    // nothing is lost. The name cell prefers the absolute path.
    c.nameTd.title = r.title;
    if (c.alloc) c.alloc.title = item.alloc === undefined
      ? xlate('tip-alloc-unknown', 'Allocated size unknown')
      : xlatef('tip-alloc-bytes', [fmtInt(item.alloc)], '{0} bytes allocated');
    if (c.files) c.files.title = item.is_dir
      ? xlatef('tip-files-count', [fmtInt(item.files)], '{0} files')
      : xlate('tip-files-dirs-only', 'Files are only counted for folders');
    if (c.dirs) c.dirs.title = item.is_dir
      ? xlatef('tip-folders-count', [fmtInt(item.dirs)], '{0} folders')
      : xlate('tip-folders-dirs-only', 'Folders are only counted for folders');
    if (c.mtime) c.mtime.title = item.mtime ? fmtDateFull(item.mtime) : xlate('tip-modified-unknown', 'Modified time unknown');
    if (c.owner) c.owner.title = item.owner || xlate('tip-owner-unknown', 'Owner unknown');

    var pct = item._pct;
    if (pct === undefined || pct === null) pct = 0;
    // Both cells belong to the optional % of parent column, which the column
    // chooser can hide; a hidden column has no cell object at all.
    if (c.pct) {
      setTxt(c.pct, fmtPct(pct));
      c.pct.title = xlatef('tip-pct-folder', [fmtPct(pct)], '{0} of the current folder');
    }
    if (c.pctFill) {
      layout(c.pctFill).width = clamp(pct, 0, 100).toFixed(2) + '%';
      layout(c.pctFill).setProperty('--s', clamp(pct, 0, 100).toFixed(0));
    }

    if (c.badges) {
      var f = item.flags || 0;
      var on = !!(f & NF_COMPRESSED), sp = !!(f & NF_SPARSE), hi = !!(f & NF_HIDDEN);
      var isDir = !!item.is_dir;
      c.badges.c.hidden = !on;
      c.badges.s.hidden = !sp;
      c.badges.h.hidden = !hi;
      if (c.attrsDir) c.attrsDir.hidden = !isDir;
      var names = [];
      if (on) names.push(xlate('flag-compressed', 'Compressed'));
      if (sp) names.push(xlate('flag-sparse', 'Sparse'));
      if (hi) names.push(xlate('flag-hidden', 'Hidden'));
      // A folder with no special flags now reads "dir" instead of a bare dash:
      // the dash is reserved for files, where "none" is the actual answer.
      c.attrsNone.hidden = isDir || names.length > 0;
      c.attrsNone.title = isDir ? '' : xlate('tip-no-attrs', 'No compressed, sparse or hidden attribute');
      c.attrsTd.title = names.length
        ? names.join(' · ')
        : (isDir ? xlate('tip-folder-attrs', 'Folder — no compressed, sparse or hidden attribute')
                 : xlate('tip-no-attrs', 'No compressed, sparse or hidden attribute'));
    }

    // Expert column: the raw flag word, so a bug report can quote the number
    // the API actually sent instead of the badges it was translated into.
    if (c.flags) {
      var rf = item.flags || 0;
      setTxt(c.flags, flagsHex(rf));
      c.flags.title = flagsHex(rf) + ' — ' + (flagNames(item).join(', ') || xlate('tip-no-flags', 'no attributes'));
    }
  }

  // ------------------------------------------------------------- connection
  var CONN_LABEL_KEY = {
    connected: 'conn-connected', offline: 'conn-offline', connecting: 'conn-connecting',
    loading: 'conn-loading', error: 'conn-error', gone: 'conn-gone'
  };
  function setConn(state, label) {
    var node = $('status-conn');
    if (!node) return;
    S.conn = { state: state, label: label || '' };
    node.setAttribute('data-state', state);
    var t = $('conn-text');
    var word = label || (state === 'ok' ? 'connected' : state === 'bad' ? 'offline' : 'connecting');
    if (t) t.textContent = xlate(CONN_LABEL_KEY[word] || word, word);
  }

  // The banner keeps its semantic source (string or a render function that
  // composes the message from the active locale) so a language switch
  // re-renders the visible text instead of leaving the old locale behind.
  // hideBanner drops the stored source along with the banner.
  var bannerSpec = null;
  function renderBanner() {
    var b = $('banner');
    if (!b || !bannerSpec) return;
    var node = $('banner-msg');
    if (node) {
      var v = typeof bannerSpec.render === 'function' ? bannerSpec.render() : bannerSpec.render;
      node.textContent = v === undefined || v === null ? '' : String(v);
    }
    var rb = $('banner-retry');
    if (rb) rb.hidden = !bannerSpec.retry;
    b.hidden = false;
  }
  function showBanner(msg, retry) {
    var b = $('banner');
    if (!b) return;
    bannerSpec = { render: msg, retry: !!retry };
    renderBanner();
  }
  function hideBanner() {
    var b = $('banner');
    if (b) b.hidden = true;
    bannerSpec = null;
  }

  // The welcome token note only applies when the service actually requires a
  // token. The element is hidden by default and the token handshake
  // happens before this page loads, so in practice only the probe below keeps
  // it hidden. web/ux-token-note pins these helpers and the hidden markup, so
  // the code path stays intact rather than being deleted. /meta may report that explicitly; when it does not, a credentialed-
  // free probe of /meta (succeeds only under --no-token) settles it.
  function metaSaysNoToken(m) {
    if (!m || typeof m !== 'object') return false;
    if (m.no_token === true || m.noToken === true) return true;
    if (m.token_required === false || m.tokenRequired === false || m.token_required === 0) return true;
    if (m.token === false || m.token === '' || m.token_enforced === false || m.tokenEnforced === false) return true;
    if (m.auth === false || m.auth_required === false) return true;
    return false;
  }
  function hideTokenNote() {
    var note = $('empty-token');
    if (!note) return;
    note.hidden = true;
    note.setAttribute('hidden', '');
  }
  function syncTokenNote(m) {
    var note = $('empty-token');
    if (!note) return;
    if (metaSaysNoToken(m)) { hideTokenNote(); return; }
    if (m && (m.token_required !== undefined || m.tokenRequired !== undefined ||
              m.token !== undefined || m.no_token !== undefined || m.noToken !== undefined ||
              m.auth !== undefined || m.auth_required !== undefined)) return;
    try {
      fetch(API + '/meta', { credentials: 'omit', cache: 'no-store' }).then(function (res) {
        if (res && res.ok) hideTokenNote();
      }, function () {});
    } catch (e) {}
  }

  // The brand line and window title carry the server-reported host; both are
  // script-written, so re-apply them after applyI18n resets the static markup
  // (brand-ver also has a data-i18n fallback tagline).
  function syncBrandMeta(m) {
    if (!m) return;
    var ver = $('brand-ver');
    if (ver) ver.textContent = 'Volundex ' + (m.version || '') + ' · ' + (m.host || xlate('local-host', 'local'));
  }

  // A sign-in link works once. After that the token itself opens the door: it
  // goes in a header, never in an address, and comes back as a cookie that no
  // script can read.
  function showSignIn() {
    S.signIn = true;
    updateEmptyTips();
    document.querySelectorAll('.welcome-paths, #drives, #empty-body').forEach(function (n) { n.hidden = true; });
    $('signin').hidden = false;
    $('signin-token').focus();
  }
  function signIn(ev) {
    ev.preventDefault();
    var token = $('signin-token').value.trim();
    var say = function (text) { $('signin-wrong').textContent = text; };
    var wrong = function () {
      say(xlate('signin-wrong', 'That token is not right. Check it and try again.'));
      $('signin-token').select();
    };
    say('');
    if (!/^[\x21-\x7e]+$/.test(token)) { wrong(); return; }
    fetch(API + '/session', {
      method: 'POST', cache: 'no-store', credentials: 'same-origin', body: '{}',
      headers: { 'Authorization': 'Bearer ' + token, 'Content-Type': 'application/json' }
    }).then(function (res) {
      if (res.ok) location.replace(location.pathname);
      else if (res.status === 401) wrong();
      else say('HTTP ' + res.status);
    }, function () {
      say(xlate('err-unreachable', 'cannot reach the local service — start it with `volundex serve`'));
    });
  }

  function loadMeta() {
    apiGet('/meta').then(function (m) {
      S.meta = m;
      setConn('ok', 'connected');
      syncBrandMeta(m);
      fillHelpMeta(m);
      syncWelcomeShortcuts();
      syncTokenNote(m);
      if (m.app) startWindowBeat(m.close_key);
      // "Analyse with Volundex" in Explorer: scan the folder that was clicked.
      // Only once - after a reload the scan is there already.
      if (m.start_path && !m.scans && !S.startedFromPath) {
        S.startedFromPath = true;
        $('scan-path').value = m.start_path;
        startScan();
      }
    }).catch(function (e) {
      setConn('bad', 'offline');
      var tips = $('empty-tips');
      if (tips) tips.textContent = '';
      if (e.status === 401) {
        // Not signed in: say so plainly, with the remedy.
        showBanner(function () {
          return xlate('banner-token-401',
            'You are not signed in. A sign-in link works once and only for ten minutes. ' +
            'Enter the access token below, or start Volundex again.');
        }, true);
        showSignIn();
        return;
      } else {
        showBanner(function () {
          return xlatef('banner-unreachable', [friendlyError(e)], 'Cannot reach the Volundex service: {0}');
        }, true);
        if (tips) {
          tips.appendChild(el('li', null, xlate('tip-start-serve', 'Start the service with `volundex serve` from a terminal.')));
          tips.appendChild(el('li', null, xlate('tip-loopback-only', 'The UI talks only to 127.0.0.1 on the origin that served it.')));
        }
      }
      var retry = $('empty-retry');
      if (retry) retry.hidden = false;
    });
  }

  // -------------------------------------------------------------- scan open
  // ------------------------------------------------- a scan that is running
  // The service keeps a running total per folder below the scan root, and the
  // three panes show it, so the wait already answers the question. The rows are
  // a preview: they have no node behind them yet and nothing can be opened.
  function pollLive() {
    if (S.liveBusy || S.ready || !S.scanId) return;
    S.liveBusy = true;
    var gen = S.gen;
    apiFetch(API + '/scans/' + encodeURIComponent(S.scanId) + '/live', { timeout: 8000 }).then(function (r) {
      if (gen !== S.gen) return;
      S.liveBusy = false;
      if (!S.ready && S.scan && S.scan.state === 'running' && r && r.state === 'running') showLive(r);
    }).catch(function () { if (gen === S.gen) S.liveBusy = false; });
  }

  function showLive(r) {
    var path = S.scan.path || '';
    var kids = (r.children || []).filter(function (n) { return n.size > 0; });
    if (!kids.length) return;
    function adopt(n, base, whole) {
      n.id = -10 - n.key;
      n.path = joinPath(base, n.name);
      n._pct = whole ? n.size / whole * 100 : 0;
      (n.children || []).forEach(function (c) { adopt(c, n.path, n.size); });
    }
    kids.forEach(function (n) { adopt(n, path, r.size); });
    // A folder keeps its colour while the order still changes around it.
    var top = kids.slice(0, 8), used = {}, slot = 0;
    kids.forEach(function (n) { n._hue = 99; });
    top.forEach(function (n) {
      var h = S.liveHue[n.id];
      if (h !== undefined && !used[h]) { used[h] = true; n._hue = h; }
    });
    top.forEach(function (n) {
      if (n._hue !== 99) return;
      while (used[slot]) slot++;
      used[slot] = true;
      n._hue = S.liveHue[n.id] = slot;
    });

    var root = { id: -2, name: path, path: path, is_dir: true, size: r.size, files: r.files, dirs: r.dirs, children: kids };
    S.live = root;
    S.rootSize = r.size;
    document.documentElement.classList.add('is-live');
    var rows = [{ node: root, depth: 0 }];
    kids.forEach(function (n) { if (n.is_dir) rows.push({ node: n, depth: 1 }); });
    treeList.setRowHeight(treeRowHeight());
    treeList.setItems(rows);
    $('tree-empty').hidden = true;
    tableList.setItems(kids);
    renderTableState();
    var n = xlatef('live-count', [fmtInt(r.total || kids.length)], '{0} so far');
    $('tree-count').textContent = '';
    $('ct-count').textContent = n;
    $('ct-count').title = n;
    setFoot($('tree-foot'), xlatef('estate-scanning', [shortText(path, 40)], 'Scanning {0}'));
    setFoot($('ct-foot'), xlate('live-foot', 'Still scanning · sizes keep growing until the scan finishes'));
    S.tm = root;
    S.tmBorn = 0;
    drawTreemap();
  }

  // The finished tree takes over, or the scan ended without one.
  function endLive(empty) {
    S.liveBusy = false;
    if (!S.live) return;
    S.live = null;
    S.tmStill = !empty;          // the rings are there already: no opening fan
    document.documentElement.classList.remove('is-live');
    if (!empty) return;
    S.rootSize = 0;
    S.tm = null;
    S.tmTop = [];
    treeList.setItems([]);
    tableList.setItems([]);
    $('ct-count').textContent = '';
    $('tree-empty').hidden = false;
    updateTreeFooter();
    setFoot($('ct-foot'), xlate('foot-no-scan', 'No scan loaded'));
    drawTreemap();
    updateTmMeta();
  }

  function resetScanState() {
    S.gen++;
    closeCtx(false);
    S.live = null;
    S.liveBusy = false;
    S.liveHue = {};
    S.tmStill = false;
    document.documentElement.classList.remove('is-live');
    clearTimeout(S.timer);
    clearTimeout(S.focusTimer);
    clearTimeout(S.findTimer);
    var fq = $('find-q'), fh = $('find-hint');
    if (fq) fq.value = '';
    if (fh) { fh.textContent = ''; fh.title = ''; }
    var fm = $('find-min');
    if (fm) setFieldError(fm, 'find-min-err', '', fm.parentNode);
    S.ready = false;
    S.root = null;
    S.core = null;
    $('core-sample').classList.remove('grow-in');
    if ($('core')) { $('core').hidden = true; $('core-sample').hidden = true; }
    S.rootSize = 0;
    S.focus = null;
    S.treeSel = -1;
    S.rowSel = null;
    S.rowSelId = -1;
    S.expanded = {};
    S.children = {};
    S.byId = {};
    S.parentOf = {};
    S.hasOwner = false;
    S.mode = 'children';
    S.search = null;
    S.flat = null;
    S.grep = null;
    S.tm = null;
    S.tmId = -1;
    S.tmRoot = -1;
    S.tmCache = {};
    S.tmTop = [];
    S.tmHover = null;
    S.tmPick = -1;
    S.dockData = {};
    S.dockMeta = {};
    S.loadPhase = false;
    S.loadVisible = false;
    clearTimeout(S.loadTimer);
    clearTimeout(S.loadGuard);
    S.view.items = [];
    S.view.rawCount = 0;
    S.view.hidden = 0;
    S.expandJob = null;
    S.delta.ready = false;
    S.delta.busy = false;
    S.delta.kind = 'none';
    S.delta.map = null;
    S.delta.label = '';
    S.delta.rootFrom = 0;
    S.delta.rootTo = 0;
    refreshXpStatus();
    syncDelta();
    syncHighlight(false);
    S.sort = { key: 'size', order: 'desc' };
    treeList.reset();
    treeList.setItems([]);
    tableList.reset();
    tableList.setItems([]);
    $('ct-grid').setAttribute('aria-rowcount', '1');
    updateSortHeaders();
    updateExports();
    clearChildrenUi();
    clearDock();
    hideTmLegend();
    updateTmMeta();
    renderTmCrumb();
    renderMultiStrip();
    renderInspector();             // or it keeps describing the previous scan
    $('ct-copy').disabled = true;
    updateDiag();
  }

  // ------------------------------------------------------------- scan tabs
  // The service owns the scans. The page keeps only ids, display names, paths
  // and states for the open tabs; switching reloads the active scan from the
  // API, so a 50k-node tree is never stored twice in the browser.
  var MAX_SCAN_TABS = 16;
  // Session storage is scoped to this tab and origin. Restore only opaque
  // ids the live service still knows, never paths, credentials or scan data.
  var tabsKey = 'volundex.openTabs', pendingTabs;
  try { pendingTabs = JSON.parse(sessionStorage.getItem(tabsKey)); } catch (e) {}
  function rememberTabs() {
    try {
      sessionStorage.setItem(tabsKey, JSON.stringify({
        ids: S.tabs.map(function (t) { return t.id; }), active: S.scanId
      }));
    } catch (e) {}
  }
  function restoreTabs() {
    var saved = pendingTabs;
    pendingTabs = null;
    if (!saved || !Array.isArray(saved.ids) || S.tabs.length || S.scanId || S.startedFromPath) return;
    saved.ids.slice(-MAX_SCAN_TABS).forEach(function (id) {
      var scan = S.recent.find(function (s) { return s.id === id; });
      if (scan) upsertScanTab(scan);
    });
    if (findScanTab(saved.active)) openScan(saved.active);
    else renderScanTabs();
  }
  function scanTabName(path, fallback) {
    var s = String(path || '').replace(/[\\/]+$/, '');
    if (!s) return fallback || 'scan';
    if (/^[A-Za-z]:$/.test(s)) return s + '\\';
    var leaf = s.slice(Math.max(s.lastIndexOf('\\'), s.lastIndexOf('/')) + 1) || s;
    return leaf || fallback || 'scan';
  }
  function findScanTab(id) {
    for (var i = 0; i < S.tabs.length; i++) if (S.tabs[i].id === id) return S.tabs[i];
    return null;
  }
  function scanTabDomId(id) {
    return 'scan-tab-' + String(id).replace(/[^A-Za-z0-9_-]/g, '_');
  }
  function upsertScanTab(scan) {
    if (!scan || !scan.id) return null;
    var t = findScanTab(scan.id);
    if (!t) {
      t = { id: scan.id, path: '', name: '', state: '' };
      S.tabs.push(t);
      while (S.tabs.length > MAX_SCAN_TABS) {
        var drop = -1;
        for (var i = 0; i < S.tabs.length; i++) {
          if (S.tabs[i].id !== S.scanId && S.tabs[i].id !== scan.id) { drop = i; break; }
        }
        if (drop < 0) break;
        S.tabs.splice(drop, 1);
      }
    }
    if (scan.path) { t.path = String(scan.path); t.name = scanTabName(t.path, scan.id); }
    else if (!t.name) { t.name = scanTabName('', scan.id); }
    if (scan.state) t.state = String(scan.state);
    return t;
  }
  function updateTabFromScan(scan) {
    if (!scan || !scan.id) return;
    var t = findScanTab(scan.id);
    var before = t ? (t.path + '\u0001' + t.name + '\u0001' + t.state) : '';
    t = upsertScanTab(scan);
    if (!t) return;
    if (t.path + '\u0001' + t.name + '\u0001' + t.state !== before) renderScanTabs();
  }
  function scanStateText(state) {
    if (!state) return '';
    if (state === 'done') return xlate('scan-state-done', 'done');
    if (state === 'running') return xlate('scan-state-running', 'running');
    if (state === 'cancelled') return xlate('scan-state-cancelled', 'cancelled');
    if (state === 'error') return xlate('scan-state-error', 'error');
    if (state === 'gone') return xlate('conn-gone', 'gone');
    return state;
  }
  // The Scans list and the welcome resume label use the general error word
  // where the tab label uses the short state chip word.
  function scanListStateText(state) {
    if (!state) return '';
    return state === 'error' ? xlate('error-label', 'Error') : scanStateText(state);
  }
  function renderScanTabs() {
    if (!pendingTabs || S.tabs.length) {
      pendingTabs = null;
      rememberTabs();
    }
    var bar = $('scan-tabs-bar'), list = $('scan-tabs'), panel = $('scan-panel');
    if (!list) return;
    // One open scan needs no tab; on the start page every open scan shows.
    if (bar) bar.hidden = S.tabs.length < (S.scanId ? 2 : 1);
    list.textContent = '';
    S.tabs.forEach(function (t, i) {
      var state = t.state || '';
      var stateTxt = scanStateText(state);
      var wrap = el('div', 'scan-tab-wrap');
      wrap.setAttribute('role', 'presentation');
      wrap.dataset.active = t.id === S.scanId ? 'true' : 'false';
      var tab = el('button', 'scan-tab');
      tab.type = 'button';
      tab.id = scanTabDomId(t.id);
      tab.dataset.scanId = t.id;
      tab.setAttribute('role', 'tab');
      tab.setAttribute('aria-selected', t.id === S.scanId ? 'true' : 'false');
      tab.setAttribute('aria-controls', 'scan-panel');
      tab.tabIndex = t.id === S.scanId || (!S.scanId && i === 0) ? 0 : -1;
      tab.setAttribute('aria-label', xlatef('tab-aria', [t.name || t.id]) +
        (t.path ? ' — ' + t.path : '') + (stateTxt ? ' (' + stateTxt + ')' : ''));
      tab.title = (t.path || t.name || t.id) + (stateTxt ? ' — ' + stateTxt : '');
      var dot = el('span', 'scan-tab-dot' + (state ? ' ' + state : ''));
      dot.setAttribute('aria-hidden', 'true');
      tab.appendChild(dot);
      tab.appendChild(el('span', 'scan-tab-name', t.name || t.id));
      if (state) tab.appendChild(el('span', 'scan-tab-state', stateTxt));
      tab.addEventListener('click', function () {
        if (S.scanId === t.id) return;
        openScan(t.id, t);
      });
      tab.addEventListener('keydown', function (ev) {
        var key = ev.key;
        if (key === 'ArrowRight' || key === 'ArrowLeft' || key === 'Home' || key === 'End') {
          ev.preventDefault();
          var n = S.tabs.length;
          if (!n) return;
          var j = key === 'Home' ? 0 : key === 'End' ? n - 1 :
            (i + (key === 'ArrowRight' ? 1 : -1) + n) % n;
          var nt = S.tabs[j];
          if (!nt) return;
          if (S.scanId !== nt.id) openScan(nt.id, nt);
          var nb = $(scanTabDomId(nt.id));
          if (nb) nb.focus();
        } else if (key === 'Delete') {
          ev.preventDefault();
          closeScanTab(t.id);
        }
      });
      var x = el('button', 'scan-tab-close', '×');
      x.type = 'button';
      x.dataset.closeScan = t.id;
      x.setAttribute('aria-label', xlatef('tab-close-aria', [t.name || t.id]));
      x.title = xlate('tab-close-title', 'Close this tab — the scan stays in the Scans list');
      x.addEventListener('click', function (ev) {
        ev.stopPropagation();
        closeScanTab(t.id);
      });
      wrap.appendChild(tab);
      wrap.appendChild(x);
      wrap.addEventListener('focusin', function () { showInStrip(list, wrap); });
      list.appendChild(wrap);
    });
    // Drawing the strip again scrolls it back to the start.
    showInStrip(list, list.querySelector('[data-active="true"]'));
    if (panel) {
      if (S.scanId && findScanTab(S.scanId)) {
        panel.setAttribute('aria-labelledby', scanTabDomId(S.scanId));
        panel.removeAttribute('aria-label');
      } else {
        panel.removeAttribute('aria-labelledby');
        panel.setAttribute('aria-label', xlate('scan-workspace', 'Scan workspace'));
      }
    }
  }
  // Scrolls a sideways strip just far enough to show all of one item in it.
  function showInStrip(strip, item) {
    if (!item) return;
    var s = strip.getBoundingClientRect(), r = item.getBoundingClientRect();
    if (r.right > s.right) strip.scrollLeft += Math.min(r.right - s.right, r.left - s.left);
    else if (r.left < s.left) strip.scrollLeft -= s.left - r.left;
  }
  // The start page: no scan on screen. Open scans keep running and stay one
  // click away in the tab strip.
  function goStart() {
    S.scanId = null;
    resetScanState();
    S.scan = null;
    S.focus = null;
    renderScanTabs();
    showWelcome(true);
    // The welcome's Reopen button was last evaluated while a scan
    // was open (so it hid itself). Re-run the same welcome/resume sync the
    // initial load uses, then refresh the list from the service.
    syncWelcomeShortcuts();
    loadRecent();
    hideBanner();
    hideProgress();
    setScanning(false);
    setConn('ok', 'connected');
    ['st-files', 'st-dirs', 'st-size', 'st-rate', 'st-engine', 'st-elapsed'].forEach(function (sid) {
      var n = $(sid); if (n) { n.textContent = '—'; n.title = ''; }
    });
    var scope = $('st-scope'); if (scope) { scope.textContent = xlate('status-no-scan', 'No scan'); scope.title = ''; }
    var total = $('st-total'); if (total) total.textContent = '—';
    var eng = $('status-engine'); if (eng) eng.textContent = xlate('status-engine-idle', 'engine —');
    var elapsed = $('status-elapsed'); if (elapsed) elapsed.textContent = '—';
    var errs = $('status-errors'); if (errs) { errs.textContent = xlate('status-errors-zero', '0 errors'); }
    var sel = $('status-sel'); if (sel) sel.textContent = xlate('status-nothing-selected', 'Nothing selected');
    scheduleTreemap();
  }

  function closeScanTab(id) {
    var idx = -1;
    for (var i = 0; i < S.tabs.length; i++) if (S.tabs[i].id === id) { idx = i; break; }
    if (idx < 0) return;
    var wasActive = S.scanId === id;
    var name = S.tabs[idx].name || id;
    S.tabs.splice(idx, 1);
    if (!wasActive) {
      renderScanTabs();
      toast(xlatef('toast-tab-closed', [name], 'Closed tab {0}'));
      return;
    }
    if (S.tabs.length) {
      var next = S.tabs[Math.min(idx, S.tabs.length - 1)];
      openScan(next.id, next);
      var nb = $(scanTabDomId(next.id));
      if (nb) nb.focus();
    } else {
      goStart();
    }
    toast(wasActive && !S.tabs.length
      ? xlatef('toast-tab-closed', [name], 'Closed tab {0}')
      : xlatef('toast-tab-closed-kept', [name], 'Closed tab {0} — scan kept in memory'));
  }

  function openScan(id, meta) {
    resetScanState();
    S.scanId = id;
    if (!meta) {
      for (var ri = 0; ri < (S.recent || []).length; ri++) {
        if (S.recent[ri] && S.recent[ri].id === id) { meta = S.recent[ri]; break; }
      }
    }
    var initial = meta || { id: id };
    upsertScanTab({ id: id, path: initial.path || '', state: initial.state || '' });
    renderScanTabs();
    setConn('busy', 'loading');
    setScanning(true);
    var gen = S.gen;
    apiGet('/scans/' + encodeURIComponent(id)).then(function (scan) {
      if (gen !== S.gen) return;
      S.scan = scan;
      updateTabFromScan(scan);
      scanPath_set(scan.path);
      updateTelemetry(scan);
      updateStatus();
      renderProgress(scan);
      if (scan.state === 'done') {
        notifyScanTerminal(scan);
        loadDone();
      } else if (scan.state === 'running') {
        showWelcome(false);
        renderTableState();
        poll();
      } else {
        var msgFn = function () {
          return scanFailureText(scan);
        };
        var msg = msgFn();
        showWelcome(false);
        showBanner(msgFn, true);
        setTableEmpty(msg, true);
        setConn('bad', 'error');
        setScanning(false);
        notifyScanTerminal(scan);
      }
    }).catch(function (e) {
      if (gen !== S.gen) return;
      var tb = findScanTab(id);
      if (tb) { tb.state = 'error'; renderScanTabs(); }
      setConstatusError(e);
      showBanner(function () { return friendlyError(e); }, true);
      setScanning(false);
      setConn('bad', 'offline');
      showWelcome(false);
      setTableEmpty(e.message, true);
    });
  }

  function setConstatusError(e) {
    setTableEmpty(xlatef('scan-open-failed', [e.message], 'Could not open that scan: {0}'), true);
  }

  function syncPathTitle(input) {
    if (!input) return;
    var v = String(input.value || '').trim();
    input.title = v ? v + ' — ' + xlate('scan-path-label', 'Folder or volume to scan') : xlate('scan-path-title', 'Folder or volume root to scan');
    // The full path travels in title and the accessible name even when the
    // field is visibly ellipsized; the input value itself stays editable.
    input.setAttribute('aria-label', v ? xlate('scan-path-label', 'Folder or volume to scan') + ': ' + v : xlate('scan-path-label', 'Folder or volume to scan'));
    var wrap = input.parentElement;
    var mirror = $('scan-path-mirror');
    if (mirror) mirror.textContent = input.value || '';
    if (wrap && wrap.classList) {
      // Inputs cannot paint text-overflow:ellipsis. Mark the wrapper when the
      // value is wider than the field so CSS can show the ellipsis mirror.
      wrap.classList.toggle('clipped', input.scrollWidth > input.clientWidth + 1);
    }
  }

  function scanPath_set(p) {
    var input = $('scan-path');
    if (input && p) {
      input.value = p;
      syncPathTitle(input);
    }
  }

  function loadDone() {
    var gen = S.gen;
    S.mode = 'children';
    showWelcome(false);
    setScanning(false);
    setConn('ok', 'connected');
    startLoadProgress();
    renderTableState();
    ensureChildren(0);
    loadDock(S.dockTab);
    loadCore();
    loadDrives();
    loadSnapshots();
    updateExports();
    // The root node arrives with the first page; focus it once it exists.
    var tries = 0;
    (function waitRoot() {
      if (gen !== S.gen) return;
      var e = S.children[0];
      if (e && e.node) {
        endLive(false);
        S.root = e.node;
        S.rootSize = e.node.size || 0;
        S.focus = e.node;
        S.treeSel = 0;
        S.expanded[0] = true;
        S.ready = true;
        bumpLoad();
        rebuildTree();
        renderTable();
        renderCrumb();
        renderTmCrumb();
        renderInspector();
        updateStatus();
        updateExports();
        updateTelemetry(S.scan);
        renderMultiStrip();
        loadTreemap(0);
        renderTmLegend();
        loadRecent().then(function () {
          if (gen !== S.gen) return;
          if (S.delta.on) loadDeltaRef(); else syncDelta();
        });
        loadDock(S.dockTab);
        return;
      }
      if (tries++ < 600) setTimeout(waitRoot, 50);
      else {
        finishLoadProgress();
        endLive(true);
        showTableState({
          kind: 'error',
          icon: 'alert',
          title: xlate('load-root-failed-title', 'The scan finished, but its root folder could not be read'),
          body: xlate('load-root-failed-body', 'The job is in memory; reloading the page retries the read.'),
          action: { label: xlate('retry', 'Retry'), run: function () { loadDone(); } }
        });
      }
    })();
  }

  // Completion/terminal toasts must not depend on a poll observing the
  // transition — short scans finish before the first poll tick (or before the
  // POST follow-up GET returns). Every path that learns a scan's terminal
  // state (openScan GET, list refresh, fast poll, resume/reopen) calls this;
  // the scan id+state pair is toasted exactly once for the page session.
  function notifyScanTerminal(scan) {
    if (!scan || !scan.id) return false;
    var st = scan.state;
    if (st !== 'done' && st !== 'cancelled' && st !== 'error') return false;
    if (S.scanNotified[scan.id] === st) return false;
    S.scanNotified[scan.id] = st;
    if (st === 'done') {
      var p = scan.progress || {};
      var r = scan.result || {};
      var files = r.files !== undefined ? r.files : (p.files !== undefined ? p.files : scan.files);
      var size = r.size !== undefined ? r.size : (p.bytes !== undefined ? p.bytes : scan.bytes);
      var elapsed = scan.elapsed_s !== undefined && scan.elapsed_s !== null ? scan.elapsed_s
        : (p.elapsed_s !== undefined && p.elapsed_s !== null ? p.elapsed_s : 0);
      toast(xlatef('toast-scan-finished', [
        fmtInt(files),
        fmtBytes(size),
        fmtDur(elapsed)
      ], 'Scan finished — {0} files, {1} in {2}'), 'ok');
    } else if (st === 'cancelled') {
      toast(xlate('toast-scan-cancelled', 'Scan cancelled'), 'bad');
    } else {
      toast(scanFailureText(scan), 'bad');
    }
    return true;
  }

  // ---------------------------------------------------------------- polling
  function poll() {
    clearTimeout(S.timer);
    if (!S.scanId) return;
    var gen = S.gen;
    apiFetch(API + '/scans/' + encodeURIComponent(S.scanId), { timeout: 8000 }).then(function (scan) {
      if (gen !== S.gen) return;
      S.scan = scan;
      updateTabFromScan(scan);
      updateTelemetry(scan);
      updateStatus();
      renderProgress(scan);
      if (scan.state === 'running') {
        pollLive();
        S.timer = setTimeout(poll, 420);
      } else if (scan.state === 'done') {
        setScanning(false);
        setConn('ok', 'connected');
        notifyScanTerminal(scan);
        if (!S.ready) loadDone();
      } else {
        setScanning(false);
        var msgFn = function () {
          return scanFailureText(scan);
        };
        var msg = msgFn();
        endLive(true);
        showBanner(msgFn, true);
        setTableEmpty(msg, true);
        setConn('bad', scan.state === 'cancelled' ? 'cancelled' : 'error');
        renderProgress(scan);
        loadRecent();
        notifyScanTerminal(scan);
      }
    }).catch(function (e) {
      if (gen !== S.gen) return;
      // A cancelled scan can vanish from the service's registry while the UI
      // is still polling it. Retry forever and the page looks alive but dead;
      // say what happened and stop instead.
      if (e && e.status === 404) {
        var goneTab = findScanTab(S.scanId);
        if (goneTab) { goneTab.state = 'gone'; renderScanTabs(); }
        setScanning(false);
        if (S.scan) S.scan.state = 'cancelled';
        endLive(true);
        hideProgress();
        if (S.stopped === S.scanId) {
          // Stopped on purpose: nothing went wrong, so nothing turns red.
          if (goneTab) { goneTab.state = 'cancelled'; renderScanTabs(); }
          setConn('ok', 'connected');
          setTableEmpty(xlate('scan-cancelled', 'Scan cancelled.'), true);
          return;
        }
        setConn('bad', 'gone');
        showBanner(function () {
          return xlate('scan-gone-banner',
            'That scan is no longer in memory — it was cancelled or the service restarted. ' +
            'Start a new scan, or pick another one from the Scans list.');
        }, true);
        setTableEmpty(xlate('scan-gone-empty', 'Scan no longer in memory'), true);
        return;
      }
      S.timer = setTimeout(poll, 1400);
    });
  }

  // Polite scan-progress live region. The progressbar's aria-valuenow is read
  // on demand, so phase/count changes are mirrored into #scan-status at most
  // once a second (and immediately for the final state).
  var scanStatusState = { at: 0, text: '' };
  function announceScanStatus(text, force) {
    var box = $('scan-status');
    if (!box || !text) return;
    var now = Date.now();
    if (text === scanStatusState.text) return;
    if (!force && now - scanStatusState.at < 1000) return;
    scanStatusState.at = now;
    scanStatusState.text = text;
    box.textContent = text;
  }

  function updateTelemetry(scan) {
    if (!scan) return;
    var p = scan.progress || {};
    var r = scan.result;
    var files = r ? r.files : p.files;
    var dirs = r ? r.dirs : p.dirs;
    var size = r ? r.size : p.bytes;
    if (scan.state === 'done' && r) {
      announceScanStatus(xlatef('status-scan-complete', [fmtInt(files || 0), fmtInt(dirs || 0), fmtBytes(size || 0),
        p.errors ? xlatef('status-errors-suffix', [fmtInt(p.errors)], ', {0} errors') : ''],
        'Scan complete: {0} files in {1} folders, {2}{3}.'), true);
    } else if (scan.state === 'running') {
      announceScanStatus(xlatef('status-scanning', [(scan.path || ''), fmtInt(files || 0),
        fmtInt(dirs || 0), fmtBytes(size || 0)], 'Scanning {0}: {1} files, {2} folders, {3}.'));
    }
    $('core').hidden = false;
    $('st-files').textContent = files === undefined ? '—' : fmtInt(files);
    $('st-dirs').textContent = dirs === undefined ? '—' : fmtInt(dirs);
    $('st-size').textContent = size === undefined ? '—' : fmtBytes(size);
    $('st-rate').textContent = p.rate_files_s ? fmtInt(p.rate_files_s) : '—';
    $('st-engine').textContent = engineName(scan.engine_used || scan.engine_requested);
    var elapsed = scan.elapsed_s !== undefined && scan.elapsed_s !== null ? scan.elapsed_s : (p.elapsed_s || 0);
    $('st-elapsed').textContent = fmtDur(elapsed);
    // Once the scan is over the live rate stops; report the whole-run average
    // so the throughput column stays meaningful after "done".
    var avgRate = 0;
    if (scan.state === 'done' && elapsed > 0 && files) avgRate = files / elapsed;
    if (!p.rate_files_s && avgRate >= 1) {
      $('st-rate').textContent = xlatef('st-rate-avg', [fmtInt(avgRate)], '{0} avg');
      $('st-rate').title = xlatef('tip-rate-avg', [fmtInt(avgRate)], 'Average over the whole scan: {0} files/s');
    } else {
      $('st-rate').title = xlatef('tip-rate-live', [p.rate_files_s ? fmtInt(p.rate_files_s) : xlate('tip-not-running', 'not running')], 'Files per second: {0}');
    }
    var unknownTxt = xlate('tip-unknown', 'unknown');
    $('st-files').title = xlatef('tip-files-scanned', [files === undefined ? unknownTxt : fmtInt(files)], 'Files scanned: {0}');
    $('st-dirs').title = xlatef('tip-dirs-scanned', [dirs === undefined ? unknownTxt : fmtInt(dirs)], 'Folders scanned: {0}');
    $('st-size').title = xlatef('tip-total-size', [size === undefined ? unknownTxt
      : xlatef('tip-size-bytes', [fmtInt(size)], '{0} bytes')], 'Total size: {0}');
    $('st-engine').title = xlatef('tip-scan-engine', [engineName(scan.engine_used || scan.engine_requested)], 'Scan engine: {0}');
    $('st-elapsed').title = xlatef('tip-elapsed', [fmtDur(elapsed)], 'Elapsed: {0}');

    $('status-engine').textContent = xlatef('status-engine-fmt', [engineName(scan.engine_used || scan.engine_requested)]);
    $('status-engine').title = xlatef('tip-scan-engine', [engineName(scan.engine_used || scan.engine_requested)], 'Scan engine: {0}');
    $('status-elapsed').textContent = xlatef('status-elapsed-fmt', [fmtDur(elapsed)]);
    $('status-errors').textContent = (p.errors || 0) === 1
      ? xlatef('status-errors-one', [fmtInt(1)])
      : xlatef('status-errors-many', [fmtInt(p.errors || 0)]);
    $('status-errors').title = xlate('tip-errors', 'Entries that could not be read (access denied or vanished)');
    $('st-scope').textContent = scan.path || xlate('status-no-scan', 'No scan');
    $('st-scope').title = scan.path || '';
    $('st-total').textContent = size === undefined ? '—' : fmtBytes(size);
    renderDrives();
    var shared = scan.engine_used === 'snapshot' ? undefined : p.links_saved;   // a saved scan does not record it
    $('st-links').textContent = fmtBytes(shared);
    $('st-links').title = shared === undefined ? '' : xlatef('status-hardlinks-names', [fmtInt(p.links || 0)], '{0} extra names for files that are counted already');
  }

  function renderProgress(scan) {
    var box = $('progress'), fill = $('progress-fill'), txt = $('progress-text');
    if (!box) return;
    if (!scan || scan.state !== 'running') {
      if (!S.loadPhase) hideProgress();
      return;
    }
    box.hidden = false;
    var p = scan.progress || {};
    // The API reports live counters but no expected total. Draw a determinate
    // bar only when a real denominator exists: a server total if the payload
    // ever carries one, or the entry count of the last finished scan of the
    // same path. The latter is an estimate and is labelled "est."; without a
    // denominator the bar stays indeterminate and the text carries the counts.
    var total = p.total || p.entries_total || 0;
    var estimated = false;
    if (!total) { total = scanEstimate(scan); estimated = total > 0; }
    var done = p.entries || ((p.files || 0) + (p.dirs || 0)) || 0;
    var bytes = p.bytes || 0, rate = p.rate_files_s || 0, el = p.elapsed_s || 0;
    var text;
    if (total > 0) {
      var pct = clamp((done / total) * 100, 0, estimated ? 99 : 100);
      box.classList.remove('indet');
      layout(fill).width = pct.toFixed(1) + '%';
      box.setAttribute('aria-valuenow', String(Math.round(pct)));
      box.setAttribute('aria-valuetext', estimated
        ? xlatef('progress-valuetext-est', [Math.round(pct), fmtInt(done), fmtInt(total)], '{0} percent, {1} of about {2} entries')
        : xlatef('progress-valuetext', [Math.round(pct), fmtInt(done), fmtInt(total)], '{0} percent, {1} of {2} entries'));
      text = xlatef('progress-scanning-est', [(scan.path || '…'), Math.round(pct), fmtInt(done),
        fmtInt(total), fmtBytes(bytes), fmtInt(rate), fmtDur(el)],
        'Scanning {0} · {1}% (est.) · {2} / {3} entries · {4} · {5} files/s · {6}');
    } else {
      box.classList.add('indet');
      box.removeAttribute('aria-valuenow');
      box.removeAttribute('aria-valuetext');
      text = xlatef('progress-scanning', [(scan.path || '…'), fmtInt(p.entries || done), fmtBytes(bytes),
        fmtInt(rate), fmtDur(el), p.errors ? xlatef('progress-errors', [fmtInt(p.errors)], ' · {0} errors') : ''],
        'Scanning {0} · {1} entries · {2} · {3} files/s · {4}{5}');
    }
    txt.textContent = text;
    txt.title = text;
    announceScanStatus(xlatef('announce-scanning', [(scan.path || '…'), fmtInt(done),
      total > 0 ? (estimated ? xlatef('announce-percent-est', [Math.round((done / total) * 100)], ', {0} percent estimated')
        : xlatef('announce-percent', [Math.round((done / total) * 100)], ', {0} percent')) : '',
      fmtBytes(bytes)], 'Scanning {0}: {1} entries{2}, {3}.'));
    $('progress').title = estimated
      ? xlate('progress-est-title', 'The percentage is estimated from the last finished scan of this folder; the entry count is live.')
      : '';
  }

  // A finished scan still has work to show: the folder tree, the treemap and
  // the analysis tables are three known steps, so the bar can be determinate
  // and honest. It appears only if the load takes longer than a blink.
  function startLoadProgress() {
    S.loadPhase = true;
    S.loadVisible = false;
    S.loadStep = 0;
    // Only these tabs read the analysis with the scan; waiting for a third step on
    // the others left the bar on screen until the guard below.
    S.loadTotal = /^(extensions|groups|owners)$/.test(S.dockTab) ? 3 : 2;
    clearTimeout(S.loadTimer);
    S.loadTimer = setTimeout(function () {
      if (!S.loadPhase) return;
      // If every step finished inside the delay, the bar never needs to appear.
      if (S.loadStep >= S.loadTotal) { finishLoadProgress(); return; }
      S.loadVisible = true;
      renderLoadProgress();
    }, 260);
    // Never let a stuck request leave the bar on screen forever.
    clearTimeout(S.loadGuard);
    S.loadGuard = setTimeout(function () { if (S.loadPhase) finishLoadProgress(); }, 12000);
  }

  function bumpLoad() {
    if (!S.loadPhase) return;
    S.loadStep = Math.min(S.loadTotal, S.loadStep + 1);
    if (S.loadStep >= S.loadTotal) {
      if (!S.loadVisible) { finishLoadProgress(); return; }
      renderLoadProgress();
      clearTimeout(S.loadTimer);
      S.loadTimer = setTimeout(finishLoadProgress, 250);
      return;
    }
    if (!S.loadVisible) return;
    renderLoadProgress();
  }

  function renderLoadProgress() {
    var box = $('progress'), fill = $('progress-fill'), txt = $('progress-text');
    if (!box || !S.loadPhase) return;
    var pct = Math.round((S.loadStep / S.loadTotal) * 100);
    box.hidden = false;
    box.classList.remove('indet');
    layout(fill).width = pct + '%';
    box.setAttribute('aria-valuenow', String(pct));
    box.setAttribute('aria-valuetext', xlatef('load-valuetext', [S.loadStep, S.loadTotal],
      'Building the view: step {0} of {1}'));
    var label = S.loadStep === 0 ? xlate('load-step-tree', 'reading the folder tree')
      : S.loadStep === 1 ? xlate('load-step-map', 'laying out the treemap') : xlate('load-step-analysis', 'reading the analysis');
    txt.textContent = xlatef('load-progress', [S.loadStep, S.loadTotal, label],
      'Building the view · {0} of {1} · {2}');
    txt.title = txt.textContent;
    box.title = '';
  }

  function finishLoadProgress() {
    S.loadPhase = false;
    S.loadVisible = false;
    clearTimeout(S.loadTimer);
    clearTimeout(S.loadGuard);
    hideProgress();
  }

  function hideProgress() {
    var box = $('progress'), fill = $('progress-fill');
    if (!box) return;
    box.hidden = true;
    box.classList.remove('indet');
    if (fill) layout(fill).width = '0%';
    box.removeAttribute('aria-valuenow');
    box.removeAttribute('aria-valuetext');
    box.title = '';
  }

  function scanEstimate(scan) {
    var want = String((scan && scan.path) || '').replace(/[\\/]+$/, '').toLowerCase();
    if (!want) return 0;
    var list = S.recent || [];
    for (var i = 0; i < list.length; i++) {
      var s = list[i];
      if (!s || s.id === scan.id || s.state !== 'done') continue;
      if (String(s.path || '').replace(/[\\/]+$/, '').toLowerCase() !== want) continue;
      var n = (s.files || 0) + (s.dirs || 0);
      if (n > 0) return n;
    }
    return 0;
  }

  function updateExports() {
    EXPORT_FORMATS.forEach(function (f) {
      var a = $('exp-' + f);
      if (!a) return;
      if (S.scanId && S.ready) {
        a.href = API + '/scans/' + encodeURIComponent(S.scanId) + '/export?format=' + f;
        a.removeAttribute('aria-disabled');
        a.title = xlatef('export-title', [f.toUpperCase()]);
        a.setAttribute('aria-label', xlatef('export-aria', [f.toUpperCase()]));
      } else {
        a.removeAttribute('href');
        a.setAttribute('aria-disabled', 'true');
        a.title = xlate('export-first', 'Scan something first');
        a.setAttribute('aria-label', xlatef('export-aria-first', [f.toUpperCase()]));
      }
    });
  }

  function setScanning(on) {
    $('scan-submit').disabled = !!on;
    $('stop-btn').hidden = !on;
    var adv = $('adv-toggle');
    if (adv) adv.disabled = false;
  }

  function startScan(ev) {
    if (ev) ev.preventDefault();
    var pathInput = $('scan-path');
    setFieldError(pathInput, 'scan-path-err', '');
    var path = pathInput.value.trim();
    if (!path) {
      setFieldError(pathInput, 'scan-path-err', function () {
        return xlate('toast-enter-path', 'Enter a folder or volume path');
      }, pathInput.parentNode);
      pathInput.focus();
      return;
    }
    syncPathTitle($('scan-path'));
    // Pressing Enter keeps focus in the field, where the editable input has
    // no ellipsis and hard-clips its right edge; blur so the mirror shows the
    // real ellipsis once the scan starts. Clicking the field edits as usual.
    if (document.activeElement === $('scan-path')) $('scan-path').blur();
    var excludes = $('scan-excludes').value.split('\n').map(function (s) { return s.trim(); }).filter(Boolean);
    var body = {
      path: path,
      engine: $('scan-engine').value,
      threads: parseInt($('scan-threads').value, 10) || 0,
      follow_reparse: !!$('scan-reparse').checked,
      include_meta: !!$('scan-meta').checked,
      dedupe_hardlinks: true,
      excludes: excludes
    };
    S.reqEngine = body.engine;
    S.reqThreads = body.threads;
    // The next visit opens with this path pre-filled (and a one-click chip).
    storeSet('volundex.lastPath', path);
    setScanning(true);
    setConn('busy', 'starting');
    hideBanner();
    // Announce the start only after POST /scans accepts it (2xx), so a
    // bad path shows the failure alone instead of a success toast followed
    // by the error. Accepted scans still toast as soon as the response lands.
    apiSend('POST', '/scans', body).then(function (r) {
      setConn('ok', 'connected');
      toast(xlatef('toast-scan-started', [path, engineName(body.engine)], 'Scan started — {0} ({1})'));
      scanPath_set(r.path);
      loadRecent();
      openScan(r.id, { id: r.id, path: r.path, state: 'running' });
    }).catch(function (e) {
      setScanning(false);
      setConn('ok', 'connected');
      if (e && (e.status === 400 || e.status === 404)) {
        setFieldError(pathInput, 'scan-path-err', function () { return friendlyError(e); });
      } else {
        showBanner(function () {
          return xlatef('scan-start-failed', [friendlyError(e)], 'Could not start the scan: {0}');
        }, false);
      }
      $('scan-submit').disabled = false;
    });
  }

  function stopScan() {
    if (!S.scanId) return;
    var sc = S.scan || {};
    var pr = sc.progress || {};
    var elapsed = sc.elapsed_s !== undefined && sc.elapsed_s !== null ? sc.elapsed_s : (pr.elapsed_s || 0);
    var files = sc.result ? (sc.result.files || 0) : (pr.files || 0);
    var id = S.scanId;
    function stop() {
      // It may have finished while the question was open.
      if (S.scanId !== id || !S.scan || S.scan.state !== 'running') return;
      S.stopped = id;
      apiSend('DELETE', '/scans/' + encodeURIComponent(id)).then(function () {
        toast(xlate('toast-scan-cancelling', 'Cancelling scan…'));
        poll();
      }).catch(function (e) { toast(e.message, 'bad'); });
    }
    if (elapsed > 60 || files > 100000) {
      askConfirm(xlate('confirm-stop-scan', 'Stop this scan? What it has found so far is not kept.'),
        xlate('confirm-stop-yes', 'Stop scan'), xlate('confirm-stop-no', 'Keep scanning'), stop);
    } else stop();
  }

  // -------------------------------------------------------------- children
  // Virtual rows are recycled. Clear the previous accessible name as well.
  function renderErrorMark(mark, count) {
    if (!mark) return;
    mark.hidden = !count;
    if (count) {
      mark.setAttribute('role', 'img');
      mark.title = nodeErrText(count);
      mark.setAttribute('aria-label', mark.title);
    } else {
      mark.removeAttribute('title');
      mark.removeAttribute('aria-label');
    }
  }

  function nodeErrText(n) {
    return (n === 1 ? xlatef('status-errors-one', [fmtInt(1)])
                    : xlatef('status-errors-many', [fmtInt(n || 0)])) +
      ' — ' + xlate('tip-errors', 'Entries that could not be read (access denied or vanished)');
  }

  // The /children parent object omits is_dir; derive it from the flag word so
  // the root row behaves like every other folder.
  function normalizeNode(n) {
    if (!n) return n;
    if (n.is_dir === undefined) n.is_dir = (n.flags & NF_DIR) !== 0;
    if (n._pct === undefined && n.pct !== undefined) n._pct = n.pct;
    n._sortName = (n.name || '').toLowerCase();
    return n;
  }

  // The service rounds its percentage; rounding that again made the table say
  // 35.3% where the folder tree said 35.2%.
  function exactShares(res) {
    var whole = res.node && res.node.size;
    if (whole) (res.children || []).forEach(function (c) { c._pct = c.size / whole * 100; });
    return res.children || [];
  }

  function registerNodes(parentId, list) {
    var ownerSeen = false;
    for (var i = 0; i < list.length; i++) {
      var n = normalizeNode(list[i]);
      S.byId[n.id] = n;
      S.parentOf[n.id] = parentId;
      if (n.owner !== undefined && n.owner !== null) ownerSeen = true;
    }
    if (ownerSeen && !S.hasOwner) {
      S.hasOwner = true;
      buildTableHead();
    }
  }

  function ensureChildren(id) {
    var e = S.children[id];
    if (e) { e.touched = Date.now(); return e; }
    e = S.children[id] = {
      id: id, node: null, items: [], total: 0, offset: 0,
      loading: false, complete: false, error: null, touched: Date.now()
    };
    fetchPage(e, 0);
    return e;
  }

  function fetchPage(e, offset) {
    if (e.loading) return;
    e.loading = true;
    var gen = S.gen;
    var url = API + '/scans/' + encodeURIComponent(S.scanId) + '/children/' + e.id +
      '?limit=' + PAGE + '&offset=' + offset + '&sort=size&order=desc' +
      (S.wantOwner ? '&owner=1' : '');
    apiFetch(url, { timeout: 30000 }).then(function (res) {
      if (gen !== S.gen) return;
      e.loading = false;
      e.node = e.node || normalizeNode(res.node);
      if (S.rootSize === 0 && res.node && res.node.size) S.rootSize = res.node.size;
      if (!S.byId[res.node.id]) S.byId[res.node.id] = e.node;
      registerNodes(e.id, exactShares(res));
      e.items = e.items.concat(res.children || []);
      e.total = res.total || e.items.length;
      e.offset = e.items.length;
      e.complete = e.items.length >= e.total;
      e.touched = Date.now();
      onChildrenChanged(e);
      if (!e.complete && e.items.length < PAGE * AUTO_PAGES) fetchPage(e, e.items.length);
    }).catch(function (err) {
      if (gen !== S.gen) return;
      e.loading = false;
      e.error = err.message;
      onChildrenChanged(e);
      toast(xlatef('toast-folder-load-failed', [err.message], 'Could not load folder: {0}'), 'bad');
    });
  }

  function onChildrenChanged(e) {
    if (S.focus && S.focus.id === e.id && S.mode === 'children') renderTable();
    if (S.expanded[e.id] || e.id === 0) rebuildTree();
    if (e.id === 0) renderMultiStrip();   // the merged root's children are the scan roots
    if (S.focus && S.focus.id === e.id) {
      renderCrumb();
      renderInspector();
      updateStatus();
    }
    // A rule-driven expansion walks the frontier again as each branch lands.
    if (S.expandJob && !S.expandJob.done && !S.expandJob.busy) expandRun();
  }

  // ------------------------------------------------------------------- tree
  function rebuildTree() {
    if (S.live) return;            // the preview owns the rows until the tree is in
    var rows = [];
    var seen = {};

    function walk(id, depth) {
      if (seen[id] || depth > 64) return;
      seen[id] = true;
      var e = S.children[id];
      if (!e) return;
      for (var i = 0; i < e.items.length; i++) {
        var n = e.items[i];
        if (!n.is_dir) continue;
        rows.push({ node: n, depth: depth });
        if (S.expanded[n.id]) {
          if (S.children[n.id]) walk(n.id, depth + 1);
          else ensureChildren(n.id);
        }
      }
    }

    if (S.root) {
      rows.push({ node: S.root, depth: 0, root: true });
      if (S.expanded[0]) walk(0, 1);
    }

    S.treeRows = rows;
    treeList.setRowHeight(treeRowHeight());
    treeList.setItems(rows);

    $('tree-grid').setAttribute('aria-rowcount', String(rows.length + 1));
    $('tree-count').textContent = rows.length ? xlatef('tree-count-rows', [fmtInt(rows.length)], '{0} rows') : '';
    $('tree-count').title = rows.length
      ? xlatef('tree-count-title', [fmtInt(rows.length)], '{0} visible folder rows; branches load as you expand them') : '';
    var te = $('tree-empty');
    if (te) {
      te.hidden = rows.length > 0 || !S.ready;
      te.textContent = S.ready ? xlate('empty-no-folders', 'No folders') : xlate('empty-no-scan', 'No scan yet');
    }
    markTreeSelection();
    updateTreeFooter();
  }

  function markTreeSelection() {
    if (!treeList) return;
    treeList.els.forEach(function (node, idx) {
      var row = treeList.items[idx];
      var on = !!(row && row.node && row.node.id === S.treeSel);
      node.classList.toggle('sel', on);
      node.setAttribute('aria-selected', on ? 'true' : 'false');
    });
    var grid = $('tree-grid');
    var idx = indexOfNode(S.treeRows || [], S.treeSel);
    grid.setAttribute('aria-activedescendant', idx >= 0 ? 'tr-' + S.treeSel : '');
  }

  function treeRowHeight() {
    var v = getComputedStyle(document.documentElement).getPropertyValue('--row-h');
    return parseInt(v, 10) || 26;
  }
  function tableRowHeight() { return treeRowHeight(); }

  function indexOfNode(rows, id) {
    for (var i = 0; i < rows.length; i++) if (rows[i].node.id === id) return i;
    return -1;
  }

  function updateTreeFooter() {
    var foot = $('tree-foot');
    if (!foot) return;
    if (!S.ready) { setFoot(foot, xlate('foot-select-folder', 'Select a folder to inspect it')); return; }
    var e = S.focus ? S.children[S.focus.id] : null;
    var bits = [];
    if (e) {
      bits.push(xlatef('foot-folders-shown', [fmtInt(e.items.filter(function (n) { return n.is_dir; }).length)]));
      bits.push(e.items.length < e.total ? xlatef('foot-loaded', [fmtInt(e.items.length), fmtInt(e.total)]) : xlate('foot-all-loaded', 'all loaded'));
    }
    setFoot(foot, bits.join(' · '));
    foot.title = xlatef('tree-foot-keys', [bits.join(' · ')],
      '{0} — keyboard: ↑↓ move · → expand · ← collapse · Enter open');
  }

  function toggleExpand(id) {
    if (S.expanded[id]) {
      delete S.expanded[id];
    } else {
      S.expanded[id] = true;
      ensureChildren(id);
    }
    rebuildTree();
  }

  function collapseAll() {
    if (S.expandJob) finishExpand(true);
    var keep = {};
    if (S.focus) keep[S.focus.id] = true;
    keep[0] = true;
    S.expanded = keep;
    rebuildTree();
  }

  function selectTreeNode(id, opts) {
    opts = opts || {};
    var node = S.byId[id] || (S.focus && S.focus.id === id ? S.focus : null);
    if (!node) return;
    S.treeSel = id;
    if (S.rowSelId !== -1) { S.rowSel = null; S.rowSelId = -1; markTableSelection(); }
    markTreeSelection();
    var idx = indexOfNode(S.treeRows || [], id);
    if (idx >= 0) treeList.scrollToIndex(idx);
    renderInspector();
    updateStatus();
    if (richTipVisible() && lastInput === 'keyboard') focusRichTip();
    clearTimeout(S.focusTimer);
    var gen = S.gen;
    if (opts.immediate) {
      focusNode(node, opts);
    } else {
      S.focusTimer = setTimeout(function () {
        if (gen !== S.gen) return;
        focusNode(node, opts);
      }, 90);
    }
  }

  function focusNode(node, opts) {
    if (!node) return;
    opts = opts || {};
    if (!node.is_dir && !opts.force) return;
    S.focus = node;
    S.rowSel = null;
    S.rowSelId = -1;
    if (!opts.keepMode) S.mode = 'children';
    if (S.mode !== 'search' && S.mode !== 'grep') {
      var q = $('find-q');
      if (q && q.value) { q.value = ''; $('find-hint').textContent = ''; }
    }
    setSeg('children');
    renderCrumb();
    renderTmCrumb();
    renderInspector();
    updateStatus();
    renderMultiStrip();
    ensureChildren(node.id);
    var sc = $('ct-scroll');
    if (sc) sc.scrollTop = 0;
    renderTable();
    loadTreemap(node.id);
    // The Owners panel describes one folder, so it follows the current one.
    if (S.dockTab === 'owners') loadOwners(false);
    if (opts.expand) {
      S.expanded[node.id] = true;
      rebuildTree();
    }
    if (opts.reveal) revealInTree(node.id);
  }

  function revealInTree(id) {
    var chain = [];
    var cur = id;
    var guard = 0;
    while (guard++ < 128) {
      var p = S.parentOf[cur];
      if (p === undefined || p === null) break;
      chain.push(p);
      if (p === 0) break;
      cur = p;
    }
    chain.reverse();
    for (var i = 0; i < chain.length; i++) {
      S.expanded[chain[i]] = true;
      ensureChildren(chain[i]);
    }
    S.expanded[id] = true;
    S.treeSel = id;
    rebuildTree();
    var idx = indexOfNode(S.treeRows || [], id);
    if (idx >= 0) treeList.scrollToIndex(idx);
  }

  function goUp() {
    if (!S.focus) return;
    var p = S.parentOf[S.focus.id];
    if (p === undefined) return;
    var node = S.byId[p];
    if (node) { selectTreeNode(p, { immediate: true }); }
  }

  function pathOfNode(n) {
    if (!n) return '';
    if (n._path) return n._path;
    if (n.path) { n._path = n.path; return n.path; }
    var guard = 0;
    var cur = n;
    var parts = [n.name || ''];
    while (guard++ < 128) {
      var pid = S.parentOf[cur.id];
      if (pid === undefined) break;
      var parent = S.byId[pid];
      if (!parent) break;
      if (parent.path) {
        parts.unshift(parent.path);
        break;
      }
      parts.unshift(parent.name || '');
      cur = parent;
      if (pid === 0) break;
    }
    var s = parts.join('\\').replace(/\\\\+/g, '\\');
    n._path = s;
    return s;
  }

  // ------------------------------------------------------------ node facts
  // One vocabulary for attribute names, shared by the inspector, the expert
  // column and the rich tooltip, so the three can never disagree.
  function flagNames(n) {
    var f = (n && n.flags) || 0;
    var out = [];
    if (f & NF_DIR) out.push(xlate('flag-directory', 'Directory'));
    if (f & NF_REPARSE) out.push(xlate('flag-reparse', 'Reparse point'));
    if (f & NF_HIDDEN) out.push(xlate('flag-hidden', 'Hidden'));
    if (f & NF_SYSTEM) out.push(xlate('flag-system', 'System'));
    if (f & NF_COMPRESSED) out.push(xlate('flag-compressed', 'Compressed'));
    if (f & NF_SPARSE) out.push(xlate('flag-sparse', 'Sparse'));
    if (f & NF_HARDLINK) out.push(xlate('flag-hardlink', 'Hardlink'));
    if (f & NF_META) out.push(xlate('flag-ntfs', 'NTFS metafile'));
    return out;
  }

  function flagsHex(f) {
    var v = (f || 0) >>> 0;
    var h = v.toString(16).toUpperCase();
    while (h.length < 2) h = '0' + h;
    return '0x' + h;
  }

  // ------------------------------------------------------------- table view
  function currentRaw() {
    if (S.mode === 'search') return S.search ? S.search.filtered : [];
    if (S.mode === 'grep') return S.grep ? S.grep.filtered : [];
    if (S.mode === 'flat') return S.flat ? S.flat.items : [];
    var e = S.focus ? S.children[S.focus.id] : null;
    if (!e) return [];
    return e.items;
  }

  function compareRows(a, b) {
    var key = S.sort.key;
    var r = 0;
    if (key === 'name') {
      var an = a._sortName || a._disp || a.name || '';
      var bn = b._sortName || b._disp || b.name || '';
      r = an < bn ? -1 : an > bn ? 1 : 0;
    } else if (key === 'pct') {
      r = (a.size || 0) - (b.size || 0);
    } else if (key === 'mtime') {
      r = (a.mtime || 0) - (b.mtime || 0);
    } else if (key === 'size' && S.delta.on && S.delta.ready && S.delta.kind !== 'none') {
      // The Size column is showing changes, so sorting on it has to sort by the
      // number actually on screen. Rows with no comparable value stay last in
      // both directions instead of masquerading as the smallest change.
      var da = deltaOf(a), db = deltaOf(b);
      if (da === null && db === null) r = 0;
      else if (da === null) return 1;
      else if (db === null) return -1;
      else r = da - db;
    } else if (key === 'size' || key === 'alloc' || key === 'files' || key === 'dirs') {
      r = (a[key] || 0) - (b[key] || 0);
    } else if (key === 'cost') {
      // Cost is a fixed multiple of allocated bytes, so the ordering is the
      // same and no per-comparison arithmetic is needed.
      r = (a.alloc || a.size || 0) - (b.alloc || b.size || 0);
    } else {
      r = (a.size || 0) - (b.size || 0);
    }
    if (r === 0) {
      var an2 = a._sortName || a.name || '';
      var bn2 = b._sortName || b.name || '';
      r = an2 < bn2 ? -1 : an2 > bn2 ? 1 : 0;
    }
    return S.sort.order === 'asc' ? r : -r;
  }

  function refreshTable() {
    if (S.live) return;
    var raw = currentRaw();
    // The hide-empty, below-threshold and file-type filters are applied here,
    // to the row list itself: the virtual list then measures, renders and
    // scrolls the filtered set, and aria-rowcount is the filtered count.
    var items = [];
    var hidden = 0;
    for (var i = 0; i < raw.length; i++) {
      if (passesViewFilters(raw[i])) items.push(raw[i]); else hidden++;
    }
    items.sort(compareRows);
    S.view.items = items;
    S.view.rawCount = raw.length;
    S.view.hidden = hidden;
    tableList.setItems(items);
    // The treegrid's row count must describe the whole list, not the ~30 rows
    // that happen to be mounted, or a screen reader announces "0 rows" while
    // the table is visibly full.
    $('ct-grid').setAttribute('aria-rowcount', String(items.length + 1));
    updateTableMeta();
    updateSortHeaders();
    updateHeadLabels();
    renderTableState();
    updateFilterSummary();
  }

  function renderTable() {
    refreshTable();
  }

  // ------------------------------------------------------- table empty states
  // Every "nothing here" is a teaching state: a glyph, a short title, one line
  // that explains why, and the single action that gets the user unstuck.
  var ESTATE_ICONS = {
    search: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round"><circle cx="10.5" cy="10.5" r="6.3"></circle><path d="m15.4 15.4 4.6 4.6"></path></svg>',
    folder: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linejoin="round"><path d="M3 6.5A1.5 1.5 0 0 1 4.5 5h4l2 2.5h9A1.5 1.5 0 0 1 21 9v9a1.5 1.5 0 0 1-1.5 1.5h-15A1.5 1.5 0 0 1 3 18Z"></path></svg>',
    chart: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round"><path d="M4 20V10M10 20V4M16 20v-6M2 20h20"></path></svg>',
    alert: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linejoin="round"><path d="M12 3.5 2.6 20h18.8Z"></path><path d="M12 9.5v5"></path><circle cx="12" cy="17.4" r=".9" fill="currentColor" stroke="none"></circle></svg>'
  };

  function shortText(s, n) {
    s = String(s || '');
    return s.length > n ? s.slice(0, n - 1) + '…' : s;
  }

  function showTableState(spec) {
    var box = $('ct-empty');
    if (!box) return;
    var key = [spec.kind || '', spec.title || '', spec.body || '',
      spec.action ? spec.action.label : '', spec.icon || ''].join('\u0001');
    if (box._stateKey !== key) {
      box._stateKey = key;
      box.textContent = '';
      var wrap = el('div', 'estate' + (spec.kind ? ' estate-' + spec.kind : ''));
      if (spec.icon && ESTATE_ICONS[spec.icon]) {
        var ic = el('div', 'estate-icon');
        ic.innerHTML = ESTATE_ICONS[spec.icon];   // constant markup, never data
        wrap.appendChild(ic);
      }
      wrap.appendChild(el('div', 'estate-title', spec.title || ''));
      if (spec.body) wrap.appendChild(el('div', 'estate-body', spec.body));
      if (spec.action) {
        var b = el('button', 'btn small estate-act', spec.action.label);
        b.type = 'button';
        b.addEventListener('click', spec.action.run);
        wrap.appendChild(b);
      }
      box.appendChild(wrap);
      box.title = spec.body || spec.title || '';
    }
    box.hidden = false;
  }

  function showSkeleton() {
    var box = $('ct-empty');
    if (!box) return;
    if (box._stateKey !== 'skel') {
      box._stateKey = 'skel';
      box.textContent = '';
      var sk = el('div', 'skel');
      sk.setAttribute('aria-hidden', 'true');
      for (var i = 0; i < 7; i++) {
        var row = el('div', 'skel-row');
        for (var c = 0; c < 4; c++) row.appendChild(el('span'));
        sk.appendChild(row);
      }
      box.appendChild(sk);
      box.appendChild(el('span', 'sr-only', xlate('loading-tree', 'Loading the folder tree…')));
      box.title = xlate('loading-tree', 'Loading the folder tree…');
    }
    box.hidden = false;
  }

  function hideTableState() {
    var box = $('ct-empty');
    if (!box) return;
    box.hidden = true;
    box._stateKey = '';
    box.title = '';
  }

  function renderTableState() {
    var box = $('ct-empty');
    if (!box) return;
    var grid = $('ct-grid');

    if (!S.ready) {
      if (S.live) {
        if (grid) grid.setAttribute('aria-busy', 'true');
        hideTableState();
        return;
      }
      if (S.scanId && S.scan && S.scan.state === 'running') {
        if (grid) grid.setAttribute('aria-busy', 'true');
        showTableState({
          kind: 'working',
          icon: 'chart',
          title: xlatef('estate-scanning', [shortText(S.scan.path || xlate('the-target', 'the target'), 48)]),
          body: xlate('estate-scanning-body', 'The counters above are live. Folders appear here as soon as their size is known.')
        });
        return;
      }
      if (S.scanId && S.scan && (S.scan.state === 'error' || S.scan.state === 'cancelled')) {
        if (grid) grid.setAttribute('aria-busy', 'false');
        if (S.scan.state === 'error' && S.scan.error) {
          showTableState({ kind: 'error', icon: 'alert',
            title: xlate('scan-failed', 'Scan failed.'), body: scanFailureText(S.scan) });
        } else {
          setTableEmpty(scanFailureText(S.scan), true);
        }
        return;
      }
      if (S.scanId) {
        if (grid) grid.setAttribute('aria-busy', 'true');
        showSkeleton();
        return;
      }
      hideTableState();
      return;
    }
    if (grid) grid.setAttribute('aria-busy', 'false');

    if (tableList.items.length !== 0) { hideTableState(); return; }

    // A filter that hides every row is not an empty folder: say which filter
    // did it and offer the one action that brings the rows back.
    if (filterActive() && (S.view.rawCount || 0) > 0) {
      showTableState({
        kind: 'search',
        icon: 'search',
        title: xlate('estate-nothing-filters', 'Nothing here matches the filters'),
        body: xlatef('estate-filters-body', [fmtInt(S.view.rawCount), describeFilters()]),
        action: { label: xlate('flt-clear', 'Clear filters'), run: clearFilters }
      });
      return;
    }

    if (S.mode === 'search') {
      var q = (S.search && S.search.q) || '';
      showTableState({
        kind: 'search',
        icon: 'search',
        title: xlate('estate-no-names', 'No names match') + (q ? ' \u201c' + shortText(q, 32) + '\u201d' : ''),
        body: xlate('estate-names-body', 'Wildcards * and ? work here, and the minimum-size and age filters also apply to results.'),
        action: { label: xlate('estate-clear-search', 'Clear search'), run: exitFind }
      });
      return;
    }
    if (S.mode === 'grep') {
      showTableState({
        kind: 'search',
        icon: 'search',
        title: xlate('estate-no-contents', 'No file contents match'),
        body: xlate('estate-contents-body', 'Content search reads at most 512 MiB per query and needs two or more characters.'),
        action: { label: xlate('estate-clear-search', 'Clear search'), run: exitFind }
      });
      return;
    }
    if (S.mode === 'flat') {
      showTableState({
        kind: 'folder',
        icon: 'folder',
        title: xlate('estate-no-descendants', 'Nothing below this folder'),
        body: xlate('estate-descendants-body', 'The descendant view keeps the largest 64 folders per level, 12 levels deep.'),
        action: {
          label: xlate('estate-back-folder', 'Back to folder'),
          run: function () {
            S.mode = 'children';
            setSeg('children');
            if (S.focus) focusNode(S.focus, { keepMode: true });
            else renderTable();
          }
        }
      });
      return;
    }

    var ent = S.focus ? S.children[S.focus.id] : null;
    if (ent && ent.error) {
      showTableState({
        kind: 'error',
        icon: 'alert',
        title: xlate('estate-cant-read', 'Could not read this folder'),
        body: ent.error,
        action: { label: xlate('retry', 'Retry'), run: function () { ent.error = null; fetchPage(ent, ent.items.length); } }
      });
      return;
    }
    if (ent && ent.loading) {
      showSkeleton();
      return;
    }
    var canUp = S.focus && S.parentOf[S.focus.id] !== undefined;
    // An unreadable folder must not look empty, even during navigation.
    var entErrs = Math.max((ent && ent.node && ent.node.errors) || 0, (S.focus && S.focus.errors) || 0);
    if (entErrs > 0) {
      showTableState({
        kind: 'error',
        icon: 'alert',
        title: xlate('estate-cant-read', 'Could not read this folder'),
        body: nodeErrText(entErrs),
        action: canUp ? { label: xlate('estate-up-level', 'Up one level'), run: goUp } : null
      });
      return;
    }
    showTableState({
      kind: 'folder',
      icon: 'folder',
      title: xlate('estate-empty-folder', 'This folder is empty'),
      body: xlate('estate-empty-body', 'No files or subfolders were found at this level.'),
      action: canUp ? { label: xlate('estate-up-level', 'Up one level'), run: goUp } : null
    });
  }

  function setEmptyMessage(box, msg) {
    if (!box) return;
    box.textContent = '';
    if (msg) box.appendChild(el('div', 'msg', msg));
  }

  // Legacy shorthand still used by a few call sites: a plain sentence or hide.
  function setTableEmpty(msg, show) {
    if (!show) { hideTableState(); return; }
    showTableState({ kind: 'info', title: msg });
  }

  function clearChildrenUi() {
    $('ct-count').textContent = '';
    $('ct-count').title = '';
    setFoot($('ct-foot'), xlate('foot-no-scan', 'No scan loaded'));
    $('tree-count').textContent = '';
    $('crumb').textContent = '';
    $('tm-crumb').textContent = '';
    setEmptyMessage($('ct-empty'), '');
    $('ct-empty').hidden = true;
  }

  function updateTableMeta() {
    var count = $('ct-count'), foot = $('ct-foot');
    var items = S.view.items;
    var total = items.length;
    var copyBtn = $('ct-copy');
    if (copyBtn) {
      copyBtn.disabled = !total;
      copyBtn.title = total
        ? xlatef('copy-tip-rows', [fmtInt(total)],
            'Copy these {0} rows as TSV (path, size, allocated, files, folders, modified) — Ctrl+C copies the selected row')
        : xlate('copy-tip-nothing', 'Nothing to copy yet');
    }

    if (S.mode === 'children' && S.focus) {
      var e = S.children[S.focus.id];
      var loaded = e ? e.items.length : 0;
      var all = e ? e.total : 0;
      var hid = S.view.hidden || 0;
      count.textContent = hid > 0
        ? xlatef('ct-count-filtered', [fmtInt(total), fmtInt(all || loaded)], '{0} of {1} shown')
        : (all > loaded ? xlatef('ct-count-partial', [fmtInt(loaded), fmtInt(all)], '{0} / {1}')
            : xlatef('ct-count-items', [fmtInt(total)], '{0} items'));
      count.title = xlatef('ct-count-title-folder',
        [count.textContent, (S.focus.path || S.focus.name || xlate('this-folder', 'this folder'))], '{0} in {1}') +
        (hid > 0 ? xlatef('ct-count-title-hidden', ['', fmtInt(hid)], '{0} — {1} rows hidden by the view filters') : '');
      var dirs = 0, files = 0, bytes = 0, allocSum = 0;
      for (var i = 0; i < items.length; i++) {
        if (items[i].is_dir) dirs++; else files++;
        bytes += items[i].size || 0;
        allocSum += (items[i].alloc !== undefined && items[i].alloc !== null)
          ? items[i].alloc : (items[i].size || 0);
      }
      var line = xlatef(dirs === 1 ? 'ct-foot-folder-one' : 'ct-foot-folder-many', [fmtInt(dirs)],
          dirs === 1 ? '{0} folder' : '{0} folders') +
        ' · ' + xlatef(files === 1 ? 'ct-foot-file-one' : 'ct-foot-file-many', [fmtInt(files)],
          files === 1 ? '{0} file' : '{0} files') + ' · ' + fmtBytes(bytes);
      if (S.price > 0 && allocSum > 0) {
        line += ' · ' + xlatef('ct-foot-est', [fmtMoney(costOf(allocSum)), fmtMoney(S.price)], 'est. {0} at {1}/GB');
      }
      if (hid > 0) line += ' · ' + xlatef('ct-foot-hidden', [fmtInt(hid)], '{0} hidden by filters');
      line += ' · ' + xlate('ct-foot-dblclick', 'double-click a folder to open it');
      var ft = setFoot(foot, line);
      if (e && e.loading) {
        ft.textContent += ' · ' + xlate('ct-foot-loading', 'loading…');
        foot.title = ft.textContent;
      } else if (e && e.total > e.items.length) {
        var more = el('button', 'ibtn', xlatef('ct-foot-more',
          [fmtInt(Math.min(PAGE, e.total - e.items.length))], 'Load {0} more'));
        more.type = 'button';
        more.title = xlate('tip-load-more', 'Load the next page of direct children');
        more.addEventListener('click', function () { fetchPage(e, e.items.length); });
        foot.appendChild(more);
        foot.title = line + ' · ' + xlatef('ct-foot-more-not-loaded',
          [fmtInt(e.total - e.items.length)], '{0} more not loaded');
      }
    } else if (S.mode === 'search') {
      count.textContent = xlatef(total === 1 ? 'ct-match-one' : 'ct-match-many', [fmtInt(total)],
        total === 1 ? '{0} match' : '{0} matches') + (S.search && S.search.truncated ? '+' : '');
      count.title = xlatef('ct-count-title-scan', [count.textContent], '{0} across the whole scan');
      setFoot(foot, xlatef('ct-foot-search', [fmtInt(SEARCH_LIMIT)],
          'Name search across the whole scan (API limit {0})') +
        (S.search && S.search.truncated ? ' · ' + xlate('ct-foot-truncated', 'truncated') : '') +
        ' · ' + xlate('ct-foot-dblclick', 'double-click a folder to open it'));
    } else if (S.mode === 'grep') {
      var g = S.grep || {};
      count.textContent = xlatef(total === 1 ? 'ct-file-one' : 'ct-file-many', [fmtInt(total)],
        total === 1 ? '{0} file' : '{0} files');
      count.title = xlatef('ct-count-title-contents', [count.textContent], '{0} with matching contents');
      setFoot(foot, xlatef('ct-foot-grep', [fmtInt(g.files_scanned || 0), fmtBytes(g.bytes_scanned || 0),
        g.budget_exhausted ? xlate('ct-foot-budget', ' · read budget exhausted') : ''],
        'Content search · {0} files scanned · {1}{2}'));
    } else if (S.mode === 'flat') {
      count.textContent = xlatef('ct-nodes', [fmtInt(total)], '{0} nodes');
      count.title = xlatef('ct-count-title-below', [count.textContent,
        (S.focus ? (S.focus.path || S.focus.name) : xlate('the-folder', 'the folder'))], '{0} below {1}');
      setFoot(foot, xlatef('ct-foot-flat', [(S.focus ? S.focus.name : ''), FLAT_DEPTH, fmtInt(FLAT_LIMIT)],
        'Descendants of {0} · largest 64 per folder · depth {1} · capped at {2} (API /tree limits)'));
    } else {
      count.title = count.textContent;
      setFoot(foot, '');
    }
    // Any mode can be filtered now, so every footer says how many rows the
    // filters removed. The children branch already appended it inline.
    if (S.view.hidden > 0) {
      var ftx = foot.querySelector('.ft-text');
      var hidTxt = xlatef('ct-foot-hidden', [fmtInt(S.view.hidden)], '{0} hidden by filters');
      if (ftx && ftx.textContent.indexOf(hidTxt) < 0) {
        ftx.textContent += ' · ' + hidTxt;
        foot.title = ftx.textContent;
      }
    }
    // Δ Size changes what the Size column means, so the footer says what it is
    // comparing against even though the totals stay absolute.
    if (S.delta.on && S.delta.ready && S.delta.kind === 'scan') {
      var ftd = foot.querySelector('.ft-text');
      var src = deltaSourceLabel();
      if (ftd && src && ftd.textContent.indexOf('Δ ') < 0) {
        ftd.textContent += ' · Δ ' + src;
        foot.title = ftd.textContent;
      }
    }
    syncColNote();
  }

  function updateHeadLabels() {
    var pctLabel = S.mode === 'children' ? xlate('col-pct', '% of parent')
      : (S.mode === 'flat' ? xlate('col-pct-folder', '% of folder') : xlate('col-pct-scan', '% of scan'));
    var ths = $('ct-head').querySelectorAll('.th');
    for (var i = 0; i < ths.length; i++) {
      var key = ths[i].dataset.col;
      var lbl = ths[i].querySelector('.lbl');
      if (lbl && key === 'pct') lbl.textContent = pctLabel;
      if (lbl && key === 'alloc' && (S.mode === 'search' || S.mode === 'grep')) lbl.textContent = xlate('insp-alloc', 'Allocated');
    }
  }

  function updateSortHeaders() {
    var ths = $('ct-head').querySelectorAll('.th');
    for (var i = 0; i < ths.length; i++) {
      if (!ths[i].classList.contains('sortable')) continue;
      var key = ths[i].dataset.col;
      if (!key) continue;
      var on = key === S.sort.key;
      ths[i].setAttribute('aria-sort', on ? (S.sort.order === 'asc' ? 'ascending' : 'descending') : 'none');
    }
  }

  function setSort(key) {
    if (!key || S.live) return;
    if (S.sort.key === key) S.sort.order = S.sort.order === 'asc' ? 'desc' : 'asc';
    else {
      S.sort.key = key;
      S.sort.order = key === 'name' || key === 'mtime' ? 'asc' : 'desc';
    }
    refreshTable();
  }

  function selectRow(item, opts) {
    if (!item) return;
    S.rowSel = item;
    S.rowSelId = item.id;
    markTableSelection();
    renderInspector();
    updateStatus();
    if (richTipVisible() && lastInput === 'keyboard') focusRichTip();
    var grid = $('ct-grid');
    grid.setAttribute('aria-activedescendant', 'ctr-' + item.id);
    if (opts && opts.focusGrid) {
      try { grid.focus({ preventScroll: true }); } catch (e) { grid.focus(); }
    }
  }

  function markTableSelection() {
    tableList.els.forEach(function (node, idx) {
      var item = tableList.items[idx];
      var on = item && item.id === S.rowSelId;
      node.classList.toggle('sel', !!on);
      node.setAttribute('aria-selected', on ? 'true' : 'false');
    });
    $('ct-grid').setAttribute('aria-activedescendant', S.rowSelId >= 0 ? 'ctr-' + S.rowSelId : '');
  }

  function tableKey(ev) {
    if (S.live) return;
    if (ev.target.closest && ev.target.closest('.dt-head')) return;
    var items = tableList.items || [];
    if (!items.length) return;
    var idx = -1;
    if (S.rowSelId >= 0) {
      for (var i = 0; i < items.length; i++) if (items[i].id === S.rowSelId) { idx = i; break; }
    }
    var page = Math.max(1, Math.floor($('ct-scroll').clientHeight / tableRowHeight()) - 1);
    var next = idx;
    switch (ev.key) {
      case 'ArrowDown': next = idx < 0 ? 0 : Math.min(items.length - 1, idx + 1); break;
      case 'ArrowUp': next = idx < 0 ? 0 : Math.max(0, idx - 1); break;
      case 'PageDown': next = idx < 0 ? 0 : Math.min(items.length - 1, idx + page); break;
      case 'PageUp': next = idx < 0 ? 0 : Math.max(0, idx - page); break;
      case 'Home': next = 0; break;
      case 'End': next = items.length - 1; break;
      case 'Enter': {
        if (idx >= 0 && items[idx].is_dir) {
          selectRow(items[idx], { focusGrid: true });
          focusNode(items[idx], { expand: true, reveal: true });
        }
        ev.preventDefault();
        return;
      }
      case 'Backspace': {
        ev.preventDefault();
        goUp();
        return;
      }
      case 'Escape': {
        if (S.mode === 'search' || S.mode === 'grep') { exitFind(); ev.preventDefault(); }
        return;
      }
      default: return;
    }
    ev.preventDefault();
    if (next < 0) next = 0;
    selectRow(items[next], { focusGrid: true });
    tableList.scrollToIndex(next);
  }

  // ------------------------------------------------------------------ tree key
  function treeKey(ev) {
    if (S.live) return;
    var rows = S.treeRows || [];
    if (!rows.length) return;
    var idx = indexOfNode(rows, S.treeSel);
    var page = Math.max(1, Math.floor($('tree-scroll').clientHeight / treeRowHeight()) - 1);
    var next = idx;

    if (ev.key.length === 1 && !ev.ctrlKey && !ev.metaKey && !ev.altKey && ev.key !== ' ') {
      typeAhead(ev.key);
      ev.preventDefault();
      return;
    }

    switch (ev.key) {
      case 'ArrowDown': next = idx < 0 ? 0 : Math.min(rows.length - 1, idx + 1); break;
      case 'ArrowUp': next = idx < 0 ? 0 : Math.max(0, idx - 1); break;
      case 'ArrowRight':
        if (idx >= 0) {
          var n = rows[idx].node;
          if (n.is_dir && !S.expanded[n.id]) { toggleExpand(n.id); }
          else if (n.is_dir && rows[idx + 1] && rows[idx + 1].depth > rows[idx].depth) { next = idx + 1; }
        }
        break;
      case 'ArrowLeft':
        if (idx >= 0) {
          var n2 = rows[idx].node;
          if (n2.is_dir && S.expanded[n2.id]) { toggleExpand(n2.id); }
          else {
            for (var p = idx - 1; p >= 0; p--) {
              if (rows[p].depth < rows[idx].depth) { next = p; break; }
            }
          }
        }
        break;
      case 'Home': next = 0; break;
      case 'End': next = rows.length - 1; break;
      case 'PageDown': next = idx < 0 ? 0 : Math.min(rows.length - 1, idx + page); break;
      case 'PageUp': next = idx < 0 ? 0 : Math.max(0, idx - page); break;
      case 'Enter': {
        if (idx >= 0) {
          var node = rows[idx].node;
          selectTreeNode(node.id, { immediate: true, expand: true, reveal: false });
        }
        ev.preventDefault();
        return;
      }
      case ' ':
        if (idx >= 0) { toggleExpand(rows[idx].node.id); }
        ev.preventDefault();
        return;
      case 'Backspace': ev.preventDefault(); goUp(); return;
      case 'Escape': if (S.mode === 'search') { exitFind(); ev.preventDefault(); } return;
      default: return;
    }
    ev.preventDefault();
    if (next < 0) next = 0;
    if (next !== idx && rows[next]) {
      selectTreeNode(rows[next].node.id, { immediate: false });
      treeList.scrollToIndex(next);
    }
  }

  var typeBuf = '', typeAt = 0;
  function typeAhead(ch) {
    var now = Date.now();
    if (now - typeAt > 700) typeBuf = '';
    typeAt = now;
    typeBuf += ch.toLowerCase();
    var rows = S.treeRows || [];
    var start = Math.max(0, indexOfNode(rows, S.treeSel));
    // A second letter may still fit the folder the first one found.
    for (var k = typeBuf.length > 1 ? 0 : 1; k <= rows.length; k++) {
      var i = (start + k) % rows.length;
      var name = (rows[i].node.name || '').toLowerCase();
      if (name.indexOf(typeBuf) === 0) {
        selectTreeNode(rows[i].node.id, { immediate: false });
        treeList.scrollToIndex(i);
        return;
      }
    }
  }

  // -------------------------------------------------------------------- find
  function exitFind() {
    var q = $('find-q');
    if (q) q.value = '';
    var h = $('find-hint');
    if (h) h.textContent = '';
    S.mode = 'children';
    S.search = null;
    S.grep = null;
    setSeg('children');
    if (S.focus) focusNode(S.focus, { keepMode: true });
    else renderTable();
  }

  function findFilters() {
    return {
      min: parseSize($('find-min').value),
      age: parseInt($('find-age').value, 10) || 0,
      kind: $('find-kind').value,
      content: $('find-content').checked
    };
  }

  function passesFilters(n, f) {
    if (f.kind === 'files' && n.is_dir) return false;
    if (f.kind === 'dirs' && !n.is_dir) return false;
    if (f.min && (n.size || 0) < f.min) return false;
    if (f.age) {
      var cutoff = Date.now() / 1000 - f.age * 86400;
      // A folder is as fresh as the newest file in it.
      var at = n.is_dir && n.newest ? n.newest : n.mtime;
      if (!at || at > cutoff) return false;
    }
    return true;
  }

  function decorateResult(n, baseSize) {
    n._pct = baseSize ? (n.size / baseSize) * 100 : 0;
    n._rel = closeTo(S.root ? S.root.path : '', n.path || '');
    n._disp = n._rel || n.name;
    n._sortName = (n._disp || '').toLowerCase();
    n._path = n.path;
  }

  function findHintText(text, title) {
    var hint = $('find-hint');
    if (!hint) return;
    hint.textContent = text || '';
    if (title !== undefined) hint.title = title || '';
  }
  function findMinValid() {
    var inp = $('find-min');
    if (!inp) return true;
    var raw = String(inp.value || '').trim();
    var ok = !raw || parseSize(raw) > 0;
    setFieldError(inp, 'find-min-err', ok ? '' : function () {
      return xlate('err-size-format', 'Enter a size such as 500M, 1,5G or 1.5T');
    }, inp.parentNode);
    return ok;
  }

  function runFind() {
    var q = $('find-q').value.trim();
    if (!S.ready) { findHintText(''); return; }
    if (!findMinValid()) { findHintText(''); return; }
    if (!q) { exitFind(); return; }
    var f = findFilters();
    if (f.content && q.length < 2) {
      findHintText(xlate('find-need-chars', '2+ chars'),
        xlate('find-need-chars-title', 'Content search needs at least two characters'));
      return;
    }

    var gen = S.gen;
    S.mode = f.content ? 'grep' : 'search';
    findHintText('…');
    setTableEmpty(f.content ? xlate('searching-contents', 'Searching file contents…')
      : xlate('searching-names', 'Searching names…'), true);

    var url;
    if (f.content) {
      url = API + '/scans/' + encodeURIComponent(S.scanId) + '/grep?q=' + encodeURIComponent(q) +
        '&limit=500&max_bytes=4194304&budget=536870912&min_size=1';
    } else {
      url = API + '/scans/' + encodeURIComponent(S.scanId) + '/search?q=' + encodeURIComponent(q) +
        '&limit=' + SEARCH_LIMIT;
    }

    apiFetch(url, { timeout: f.content ? 180000 : 60000 }).then(function (res) {
      if (gen !== S.gen) return;
      if (f.content) {
        var matches = res.matches || [];
        S.grep = { all: matches, filtered: [], files_scanned: res.files_scanned, bytes_scanned: res.bytes_scanned, budget_exhausted: res.budget_exhausted };
        for (var i = 0; i < matches.length; i++) {
          decorateResult(matches[i], S.rootSize);
          if (passesFilters(matches[i], f)) S.grep.filtered.push(matches[i]);
        }
        if (S.grep.filtered.length === 1) {
          findHintText(xlatef('find-hits-one', [fmtInt(S.grep.filtered.length)], '{0} hit'));
        } else {
          findHintText(xlatef('find-hits-many', [fmtInt(S.grep.filtered.length)], '{0} hits'));
        }
      } else {
        var hits = res.results || [];
        S.search = { all: hits, filtered: [], q: q, truncated: !!res.truncated };
        for (var j = 0; j < hits.length; j++) {
          decorateResult(hits[j], S.rootSize);
          if (passesFilters(hits[j], f)) S.search.filtered.push(hits[j]);
        }
        findHintText(fmtInt(S.search.filtered.length) + (res.truncated ? '+' : ''));
      }
      // Only a query that actually ran and returned is history.
      rememberSearch(q);
      $('ct-empty').hidden = true;
      refreshTable();
    }).catch(function (e) {
      if (gen !== S.gen) return;
      findHintText('');
      setTableEmpty(xlatef('find-failed', [e.message], 'Search failed: {0}'), true);
      toast(e.message, 'bad');
    });
  }

  function refilterFind() {
    if (!findMinValid()) { findHintText(''); return; }
    if (S.mode === 'search' && S.search) {
      var f = findFilters();
      S.search.filtered = S.search.all.filter(function (n) { return passesFilters(n, f); });
      findHintText(fmtInt(S.search.filtered.length) + (S.search.truncated ? '+' : ''));
      refreshTable();
    } else if (S.mode === 'grep' && S.grep) {
      var f2 = findFilters();
      S.grep.filtered = S.grep.all.filter(function (n) { return passesFilters(n, f2); });
      if (S.grep.filtered.length === 1) {
        findHintText(xlatef('find-hits-one', [fmtInt(S.grep.filtered.length)], '{0} hit'));
      } else {
        findHintText(xlatef('find-hits-many', [fmtInt(S.grep.filtered.length)], '{0} hits'));
      }
      refreshTable();
    }
  }

  // -------------------------------------------------------------------- flat
  function enterFlat() {
    if (!S.ready || !S.focus) return;
    S.mode = 'flat';
    setSeg('flat');
    if (S.flat && S.flat.key === S.focus.id) { refreshTable(); return; }
    setTableEmpty(xlate('collecting-descendants', 'Collecting descendants…'), true);
    var gen = S.gen;
    var focusId = S.focus.id;
    var focusSize = S.focus.size || S.rootSize || 0;
    apiFetch(API + '/scans/' + encodeURIComponent(S.scanId) + '/tree?node=' + focusId + '&depth=' + FLAT_DEPTH + '&max_nodes=' + FLAT_LIMIT, { timeout: 90000 })
      .then(function (tree) {
        if (gen !== S.gen) return;
        var out = [];
        flattenInto(tree, '', 0, out, focusSize);
        S.flat = { key: focusId, items: out, count: out.length };
        if (S.mode !== 'flat') return;
        $('ct-empty').hidden = true;
        refreshTable();
      }).catch(function (e) {
        if (gen !== S.gen) return;
        setTableEmpty(xlatef('descendants-failed', [e.message], 'Could not build the descendant view: {0}'), true);
      });
  }

  function flattenInto(node, prefix, depth, out, baseSize) {
    var kids = node.children || [];
    for (var i = 0; i < kids.length; i++) {
      var c = kids[i];
      if (!c.is_dir && c.flags !== undefined) c.is_dir = (c.flags & NF_DIR) !== 0;
      S.byId[c.id] = c;
      S.parentOf[c.id] = node.id;
      var rel = prefix ? prefix + '\\' + c.name : c.name;
      c._disp = rel;
      c._rel = rel;
      c._pct = baseSize ? (c.size / baseSize) * 100 : 0;
      c._sortName = rel.toLowerCase();
      c._depth = depth + 1;
      out.push(c);
      if (c.children && c.children.length) flattenInto(c, rel, depth + 1, out, baseSize);
    }
  }

  function setSeg(which) {
    var a = $('view-children'), b = $('view-flat');
    if (!a || !b) return;
    a.setAttribute('aria-pressed', which === 'children' ? 'true' : 'false');
    b.setAttribute('aria-pressed', which === 'flat' ? 'true' : 'false');
  }

  // ------------------------------------------------------------ treemap mode
  // Rings / Blocks / Iso / Cushion / Pie render the same folder five ways. The choice is
  // a per-browser preference like the theme, and a redraw (resize, theme,
  // drill) always comes out in the saved mode.
  var TM_MODES = ['rings', 'flat', 'iso', 'cushion', 'pie'];
  var TM_MODE_TITLE = {
    rings: 'Rings — this folder in the middle, every ring outwards is one level deeper',
    flat: 'Flat squarified blocks',
    iso: 'Isometric blocks — block height follows size',
    cushion: 'Cushion blocks — each tile shaded as a pillow lit from the top-left; nested tiles get a shallower bevel',
    pie: 'Pie of this folder; a bar list when there are more than 12 children'
  };
  var TM_MODE_TITLE_KEY = { rings: 'tm-rings-title', flat: 'tm-blocks-title', iso: 'tm-iso-title', cushion: 'tm-cushion-title', pie: 'tm-pie-title' };
  function applyTmMode(mode, save) {
    if (TM_MODES.indexOf(mode) < 0) mode = 'rings';
    S.tmMode = mode;
    if (save !== false) storeSet(TM_MODE_KEY, mode);
    document.documentElement.setAttribute('data-chart', mode);
    TM_MODES.forEach(function (m) {
      var b = $('tm-mode-' + m);
      if (!b) return;
      b.setAttribute('aria-pressed', m === mode ? 'true' : 'false');
      b.title = xlate(TM_MODE_TITLE_KEY[m] || m, TM_MODE_TITLE[m]);
    });
    // The live region and canvas label are rebuilt by the next draw.
    scheduleTreemap();
    renderTmLegend();
  }

  // ---------------------------------------------------- treemap colour legend
  // The hues are style tokens, so the legend reads the same palette the canvas
  // paints with and follows theme changes. The note line is per view mode.
  var TM_LEGEND_NOTE = {
    rings: 'colour = the 8 largest · grey = the rest',
    flat: 'colour = the 8 largest · grey = the rest',
    iso: 'colour = the 8 largest · height = size · grey = the rest',
    cushion: 'colour = the 8 largest · lit from the top left · grey = the rest',
    pie: 'colour = the 8 largest · grey = the rest'
  };
  var TM_LEGEND_KEY = { rings: 'tm-note-rings', flat: 'tm-note-flat', iso: 'tm-note-iso', cushion: 'tm-note-cushion', pie: 'tm-note-pie' };
  function renderTmLegend(force) {
    var legend = $('tm-legend');
    if (!legend) return;
    if (force) { var s0 = $('tml-swatches'); if (s0) s0.textContent = ''; }
    var sw = $('tml-swatches');
    if (sw && !sw.childNodes.length) {
      var st = tmStyle();
      for (var i = 0; i < st.hues.length; i++) {
        var s = el('span', 'tml-sw');
        layout(s).background = tilePaint(st, i, 0, 0).fill;
        s.title = xlatef('tip-size-colour', [i + 1], 'Number {0} by size in this folder');
        sw.appendChild(s);
      }
      var other = el('span', 'tml-sw');
      layout(other).background = tilePaint(st, -1, 0, 0).fill;
      other.title = xlate('tip-grey-other', 'Everything smaller than the first eight');
      sw.appendChild(other);
    }
    var note = $('tml-note');
    if (note) note.textContent = xlate(TM_LEGEND_KEY[S.tmMode] || TM_LEGEND_KEY.flat, TM_LEGEND_NOTE[S.tmMode] || TM_LEGEND_NOTE.flat);
    legend.hidden = false;
  }
  function hideTmLegend() {
    var legend = $('tm-legend');
    if (legend) legend.hidden = true;
  }

  // --------------------------------------------------------------- treemap
  // The treemap has its own root (`S.tmRoot`) so a double-click can zoom into a
  // folder without stealing the table's context. The breadcrumb, the Up button
  // and the canvas all read from that one id.
  function loadTreemap(id, opts) {
    opts = opts || {};
    S.tmId = id;
    S.tmRoot = id;
    S.tmPick = -1;
    S.tmSelected = -1;
    S.tmTop = [];
    renderTmCrumb();
    var cv0 = $('treemap');
    if (cv0) { cv0._tmTiles = 0; cv0._tmGrouped = 0; cv0._rects = []; }
    if (S.tmCache[id]) {
      S.tm = S.tmCache[id];
      S.tmBorn = Date.now();
      drawTreemap();
      updateTmMeta();
      if (opts.zoom) tmZoom(opts.zoom, opts.rect);
      return;
    }
    S.tm = null;
    var empty = $('tm-empty');
    if (empty && !S.tmStill) {
      empty.hidden = false;
      empty.classList.add('busy');
      empty.textContent = xlate('tm-empty-layout', 'Laying out the treemap…');
    }
    var gen = S.gen;
    apiFetch(API + '/scans/' + encodeURIComponent(S.scanId) + '/tree?node=' + id + '&depth=' + TM_DEPTH + '&max_nodes=' + TM_NODES, { timeout: 60000 })
      .then(function (tree) {
        if (gen !== S.gen) return;
        var node = S.byId[id] || (S.focus && S.focus.id === id ? S.focus : null);
        tree.path = (node && (node.path || pathOfNode(node))) || tree.name;
        registerTreeNodes(tree, S.parentOf[id]);
        S.tmCache[id] = tree;
        var keys = Object.keys(S.tmCache);
        if (keys.length > 10) delete S.tmCache[keys[0]];
        if (S.tmId !== id) return;
        S.tm = tree;
        S.tmBorn = S.tmStill ? 0 : Date.now();
        S.tmStill = false;
        // Draw synchronously with the data that just arrived: the chart belongs
        // to the same paint as the tables, with no resize event or later frame
        // needed to produce the first tiles.
        S.tmSizeTries = 0;
        drawTreemap();
        updateTmMeta();
        if (opts.zoom) tmZoom(opts.zoom, opts.rect);
        if (S.loadPhase) bumpLoad();
      }).catch(function () {
        if (gen !== S.gen) return;
        var e2 = $('tm-empty');
        if (e2) {
          e2.classList.remove('busy');
          e2.hidden = false;
          e2.textContent = xlate('tm-empty-unavailable', 'Treemap unavailable for this folder');
        }
        if (S.loadPhase) bumpLoad();
      });
  }

  // Make every node in a /tree response addressable so the breadcrumb can walk
  // from a drilled folder back to the scan root without another request.
  function registerTreeNodes(node, parentId) {
    if (!node) return;
    S.byId[node.id] = node;
    if (parentId !== undefined && parentId !== null) S.parentOf[node.id] = parentId;
    var kids = node.children || [];
    for (var i = 0; i < kids.length; i++) registerTreeNodes(kids[i], node.id);
  }

  function drillTreemap(id, rect) {
    if (id === undefined || id === null || id === S.tmRoot) return;
    var node = S.byId[id];
    if (!node || !node.is_dir) return;
    var out = S.tmRoot >= 0 && isAncestor(id, S.tmRoot);
    loadTreemap(id, { zoom: out ? 'out' : 'in', rect: rect });
  }

  function isAncestor(maybeAncestor, id) {
    var guard = 0, cur = id;
    while (guard++ < 128) {
      var p = S.parentOf[cur];
      if (p === undefined || p === null) return false;
      if (p === maybeAncestor) return true;
      cur = p;
    }
    return false;
  }

  function tmZoom(dir, rect) {
    var cv = $('treemap');
    if (!cv || !cv.animate || reducedMotion()) return;
    var W = cv.clientWidth || 1, H = cv.clientHeight || 1;
    var scale = 0.55, ox = '50%', oy = '50%';
    if (dir === 'in' && rect && rect.w > 0 && rect.h > 0) {
      ox = Math.round(rect.x + rect.w / 2) + 'px';
      oy = Math.round(rect.y + rect.h / 2) + 'px';
      scale = clamp(Math.min(rect.w / W, rect.h / H), 0.12, 0.92);
    } else if (dir === 'out') {
      scale = 1.22;
    }
    layout(cv).transformOrigin = ox + ' ' + oy;
    var frames = dir === 'out'
      ? [{ transform: 'scale(' + scale + ')', opacity: 0.6 }, { transform: 'scale(1)', opacity: 1 }]
      : [{ transform: 'scale(' + scale.toFixed(3) + ')', opacity: 0.5 }, { transform: 'scale(1)', opacity: 1 }];
    try {
      cv.animate(frames, { duration: 240, easing: 'cubic-bezier(.2,.75,.2,1)' });
    } catch (e) { /* older engines simply redraw without motion */ }
  }

  function tmUp() {
    if (S.tmRoot >= 0 && (!S.focus || S.tmRoot !== S.focus.id)) {
      var p = S.parentOf[S.tmRoot];
      if (p !== undefined && p !== null) { drillTreemap(p, null); return; }
    }
    goUp();
  }

  function updateTmMeta() {
    var meta = $('tm-meta');
    if (!meta) return;
    if (!S.tm) { meta.textContent = ''; meta.title = ''; return; }
    var cv = $('treemap');
    var drawn = (cv && cv._tmTiles) || S.tmTop.length || 0;
    var grouped = (cv && cv._tmGrouped) || 0;
    var sub = (cv && cv._tmSub) || 0;
    var subGrouped = (cv && cv._tmSubGrouped) || 0;
    var kids = (S.tm.children || []).length;
    meta.textContent = fmtInt(drawn) + ' ' + tmUnitWord(drawn) +
      (grouped ? ' · ' + fmtInt(grouped) + ' ' + xlate('tm-grouped', 'grouped') : '') +
      ' · ' + fmtBytes(S.tm.size);
    meta.title = xlatef('tm-meta-title', [(S.tm.path || (S.byId[S.tmRoot] && S.byId[S.tmRoot].name) || ''),
      fmtInt(kids), fmtInt(drawn),
      grouped ? xlatef('tm-meta-grouped', [fmtInt(grouped)], ' · {0} small items folded into a "smaller items" tile') : '',
      sub ? xlatef('tm-meta-sub', [fmtInt(sub)], ' · {0} detail tiles') : '',
      subGrouped ? xlatef('tm-meta-subgrouped', [fmtInt(subGrouped)], ' · {0} detail items grouped') : '',
      fmtBytes(S.tm.size)],
      'Treemap root: {0} · {1} measurable children · {2} top-level tiles{3}{4}{5} · total {6}');
  }

  function squarify(items, x, y, w, h, out) {
    if (!items.length || w <= 1 || h <= 1) return;
    var total = 0;
    for (var i = 0; i < items.length; i++) total += items[i].value;
    if (total <= 0) return;
    var scale = (w * h) / total;
    var areas = items.map(function (d) { return Math.max(0.0001, d.value * scale); });
    var idx = 0;
    while (idx < areas.length && w > 1 && h > 1) {
      var side = Math.min(w, h);
      var row = [areas[idx]];
      var sum = areas[idx];
      var best = worst(row, sum, side);
      var j = idx + 1;
      while (j < areas.length) {
        var sum2 = sum + areas[j];
        var cand = row.concat([areas[j]]);
        var w2 = worst(cand, sum2, side);
        if (w2 > best) break;
        row = cand;
        sum = sum2;
        best = w2;
        j++;
      }
      var thick = sum / side;
      var offset = 0;
      var horizontal = w >= h;
      for (var k = 0; k < row.length; k++) {
        var len = thick > 0 ? row[k] / thick : 0;
        if (horizontal) {
          out.push({ d: items[idx + k], x: x, y: y + offset, w: thick, h: len });
        } else {
          out.push({ d: items[idx + k], x: x + offset, y: y, w: len, h: thick });
        }
        offset += len;
      }
      if (horizontal) { x += thick; w -= thick; }
      else { y += thick; h -= thick; }
      idx = j;
    }
  }

  function worst(row, sum, side) {
    if (sum <= 0 || side <= 0) return Infinity;
    var rowLen = sum / side;
    var mx = 0, mn = Infinity;
    for (var i = 0; i < row.length; i++) {
      if (row[i] > mx) mx = row[i];
      if (row[i] < mn) mn = row[i];
    }
    if (mn <= 0 || rowLen <= 0) return Infinity;
    return Math.max((rowLen * rowLen) / mx, mx / (rowLen * rowLen));
  }

  // A tile smaller than this is noise, not information. Anything that would
  // land below it is folded into one "N smaller items" tile per parent.
  var TM_MIN_W = 46, TM_MIN_H = 22;
  var TM_MAX_RECTS = 2000;

  function tmChildren(node) {
    return (node.children || []).filter(function (n) { return (n.size || 0) > 0; })
      .sort(function (a, b) { return b.size - a.size; });
  }

  // Squarify, then repeatedly fold the smallest offending tile into a single
  // aggregate until every drawn node tile clears the minimum size. The loop is
  // bounded: each pass moves one node out of the drawn set.
  // The part of a folder that is not in `shown`: the service sends the 64
  // largest entries and the number of the others (`more`), and the preview of a
  // running scan has no row for small loose files. Leaving it out would draw a
  // hole in the rings and make every block look larger than it is.
  function tmLeftOut(node, shown) {
    if (!shown.length) return { count: 0, size: 0 };
    var sum = 0;
    for (var i = 0; i < shown.length; i++) sum += shown[i].size || 0;
    return { count: tmChildren(node).length - shown.length + (node.more || 0), size: Math.max(0, (node.size || 0) - sum) };
  }

  function aggregateLayout(nodes, x, y, w, h, minW, minH, out) {
    var keep = nodes.slice().sort(function (a, b) { return (b.size || 0) - (a.size || 0); });
    var rest = [];
    var laid = [];
    var guard = 0;
    while (guard++ < nodes.length + 3) {
      var items = keep.map(function (n) { return { node: n, value: n.size || 0.0001 }; });
      var restSize = out.size;
      for (var i = 0; i < rest.length; i++) restSize += rest[i].size || 0;
      if (restSize > 0) items.push({ node: null, other: true, count: rest.length + out.count, value: restSize });
      items.sort(function (a, b) { return b.value - a.value; });
      laid = [];
      squarify(items, x, y, w, h, laid);
      var bad = null;
      for (var k = 0; k < laid.length; k++) {
        if (laid[k].d.other) continue;
        if (laid[k].w < minW || laid[k].h < minH) { bad = laid[k].d.node; break; }
      }
      if (!bad) break;
      // Fold from the small end, several at a time while the list is long. A
      // large folder that came out thin gets room when the small ones go;
      // folding the thin one itself hid a 449 MiB folder in "smaller items".
      if (!keep.length) break;
      rest = keep.splice(-Math.max(1, Math.floor(keep.length / 24))).concat(rest);
    }
    return { rects: laid, rest: rest };
  }

  var F_UI = '"Segoe UI Variable Text", "Segoe UI", system-ui, sans-serif';
  var F_NUM = 'Bahnschrift, "DIN Alternate", "Segoe UI", system-ui, sans-serif';

  function tmStyle() {
    var cs = getComputedStyle(document.documentElement);
    function v(name, def) { return cs.getPropertyValue(name).trim() || def; }
    var hues = [];
    for (var i = 1; i <= 8; i++) hues.push(parseCssColor(v('--tm-' + i, '#62577A')));
    return {
      hues: hues,
      rest: parseCssColor(v('--tm-rest', '#62577A')),
      panel: v('--panel', '#1C1826'),
      panelRgb: parseCssColor(v('--panel', '#1C1826')),
      pick: v('--focus', '#7CCFF1'),
      other: v('--tm-other', '#2E273D'),
      otherLine: v('--tm-other-line', '#83779B'),
      otherInk: v('--tm-other-ink', '#ECE8F3'),
      // Cushion shading strengths, per theme (see the tokens in styles.css).
      cushionHi: parseFloat(v('--tm-cushion-hi', '')) || 0.12,
      cushionLo: parseFloat(v('--tm-cushion-lo', '')) || 0.38,
      // Plain ink tokens for text drawn on the panel itself: the same pairs
      // the DOM uses, so both themes inherit the contrast measured in
      // docs/UI-CONTRAST.md.
      ink: v('--text', '#ECE8F3'),
      muted: v('--muted', '#BDB4CD'),
      dim: v('--dim', '#A79DBA'),
      sel: v('--sel', 'rgba(69,183,226,.2)'),
      hover: v('--hover', 'rgba(236,232,243,.055)'),
      track: v('--track', 'rgba(236,232,243,.1)')
    };
  }

  // The paint of one tile: fill and ink. `hue` is the size rank inside the
  // folder (0 = largest); anything past the eighth, or -1, stays unstained, so
  // a colour always means one folder and is never handed out twice. Deeper
  // levels fade towards the panel. The ink is white or plum, whichever reads
  // better on what the tile really shows (cushion highlight `hiA` included);
  // should neither reach 4.5:1, the fill moves away from the ink until it does.
  var INK_LIGHT = { r: 255, g: 255, b: 255, a: 1 }, INK_DARK = { r: 27, g: 20, b: 38, a: 1 };
  var TM_DEPTH_MIX = [0, 0.22, 0.40, 0.55];
  var tilePaintCache = {};
  function mixRgb(a, b, t) {
    return { r: a.r + (b.r - a.r) * t, g: a.g + (b.g - a.g) * t, b: a.b + (b.b - a.b) * t, a: 1 };
  }
  function rgbCss(c) { return 'rgb(' + Math.round(c.r) + ', ' + Math.round(c.g) + ', ' + Math.round(c.b) + ')'; }
  function tilePaint(st, hue, depth, hiA) {
    var base = hue >= 0 && hue < st.hues.length ? st.hues[hue] : st.rest;
    var hi = hiA > 0 ? Math.min(1, hiA) : 0;
    var key = rgbCss(base) + rgbCss(st.panelRgb) + depth + '|' + hi;
    if (tilePaintCache[key]) return tilePaintCache[key];
    var c = mixRgb(base, st.panelRgb, TM_DEPTH_MIX[clamp(depth, 0, TM_DEPTH_MIX.length - 1)]);
    var light = true;
    for (var i = 0; i < 60; i++) {
      var onLight = contrastOf(INK_LIGHT, mixRgb(c, INK_LIGHT, hi)), onDark = contrastOf(INK_DARK, c);
      light = onLight >= onDark;
      if (Math.max(onLight, onDark) >= 4.5) break;
      c = mixRgb(c, light ? INK_DARK : INK_LIGHT, 0.04);
    }
    var out = { fill: rgbCss(c), ink: light ? '#FFFFFF' : '#1B1426' };
    tilePaintCache[key] = out;
    return out;
  }

  // --------------------------------------------------------- cushion shading
  // A cushioned tile is the same rectangle as a flat tile: no projection, no
  // geometry to distort. Only the fill changes. Each tile is a shallow dome,
  //   h(u,v) = (1 - a^2)(1 - b^2),  a = 2u-1, b = 2v-1
  // lit from the upper left, so its left and top flanks turn towards the light
  // (a white highlight) and its right and bottom flanks turn away from it (a
  // black shadow). Lambert of that normal is baked into a 65x65 alpha table
  // once per theme; a single downsampled pass then paints every dome at once.
  // The bevel is per-tile and tied to hierarchy depth: top-level tiles get the
  // full dome, nested depth-1 tiles a shallower one (0.64x), so a child reads
  // as sitting inside its parent instead of fighting it. The per-pixel work
  // is bounded by the canvas, never by the tile count, which is what keeps a
  // 5,000-tile tree inside one frame.
  var CUSH_SAMPLES = 65;            // profile samples per axis (u and v)
  var CUSH_DEPTH_MUL = [1, 0.64];   // bevel strength by rect depth
  var cushionTbl = { key: '', tbl: null };

  function cushionTable(hiA, loA) {
    var key = hiA.toFixed(3) + ':' + loA.toFixed(3);
    if (cushionTbl.key === key) return cushionTbl.tbl;
    var n = CUSH_SAMPLES, n1 = n - 1, count = n * n;
    var offs = new Float32Array(count);
    // Light from the upper left, a little above the surface.
    var lx = -0.46, ly = -0.60, lz = 0.66;
    var ll = Math.sqrt(lx * lx + ly * ly + lz * lz);
    lx /= ll; ly /= ll; lz /= ll;
    var amp = 1.15, maxUp = 1e-6, maxDn = 1e-6;
    for (var j = 0; j < n; j++) {
      var b = (j / n1) * 2 - 1;
      for (var i = 0; i < n; i++) {
        var a = (i / n1) * 2 - 1;
        // Surface normal (x, y, 1) with dh/du = -4*amp*a*(1-b^2).
        var nx = 4 * amp * a * (1 - b * b);
        var ny = 4 * amp * b * (1 - a * a);
        var cos = (nx * lx + ny * ly + lz) / Math.sqrt(nx * nx + ny * ny + 1);
        // A flat tile's normal is (0,0,1), so its cosine is lz: measuring
        // against that puts "no change" at the middle of the gradient instead
        // of at a grey level that would wash the whole treemap out.
        var off = cos - lz;
        offs[j * n + i] = off;
        if (off > maxUp) maxUp = off;
        if (-off > maxDn) maxDn = -off;
      }
    }
    var tbl = new Int8Array(count);
    for (var k = 0; k < count; k++) {
      var o = offs[k];
      var alpha = o > 0 ? (o / maxUp) * hiA : (o / maxDn) * loA;
      // Signed alpha byte: positive paints white, negative paints black.
      tbl[k] = Math.min(127, Math.round(alpha * 255));
    }
    cushionTbl.key = key;
    cushionTbl.tbl = tbl;
    return tbl;
  }

  var cushBuf = { cvs: null, img: null, u32: null };

  function drawCushion(ctx, W, H, rects, st) {
    if (!rects.length) return;
    // One third to a quarter of the canvas holds the whole gradient; the
    // upscale is what makes it read as a soft dome rather than banded steps.
    // A 46 px tile still gets ~15 samples, and the shading cost is ~1/9 of a
    // full-resolution per-pixel pass.
    var div = clamp(Math.round(W / 320), 2, 4);
    var sw = Math.max(2, Math.ceil(W / div)), sh = Math.max(2, Math.ceil(H / div));
    if (!cushBuf.cvs) cushBuf.cvs = document.createElement('canvas');
    var cvs = cushBuf.cvs;
    if (cvs.width !== sw || cvs.height !== sh) {
      cvs.width = sw; cvs.height = sh;
      cushBuf.img = null; cushBuf.u32 = null;
    }
    var ictx = cvs.getContext('2d');
    if (!cushBuf.img) {
      cushBuf.img = ictx.createImageData(sw, sh);
      cushBuf.u32 = new Uint32Array(cushBuf.img.data.buffer);
    }
    var img = cushBuf.img, buf = cushBuf.u32;
    if (!img || !buf) return;
    // A transparent pixel is "no change", so the whole buffer starts neutral.
    buf.fill(0);

    var tbl = cushionTable(st.cushionHi, st.cushionLo);
    var sx = sw / W, sy = sh / H, n1 = CUSH_SAMPLES - 1;
    for (var k = 0; k < rects.length; k++) {
      var r = rects[k];
      if (r.w < 2 || r.h < 2) continue;
      var depthMul = r.depth ? CUSH_DEPTH_MUL[Math.min(r.depth, CUSH_DEPTH_MUL.length - 1)] : 1;
      // The 1 px inset leaves the gap stroke that separates tiles untouched, so
      // two neighbouring domes never blend into one smeared edge.
      var x0 = (r.x + 1) * sx, y0 = (r.y + 1) * sy;
      var x1 = (r.x + r.w - 1) * sx, y1 = (r.y + r.h - 1) * sy;
      var ix0 = Math.floor(x0), iy0 = Math.floor(y0);
      var ix1 = Math.ceil(x1), iy1 = Math.ceil(y1);
      if (ix0 < 0) ix0 = 0;
      if (iy0 < 0) iy0 = 0;
      if (ix1 > sw - 1) ix1 = sw - 1;
      if (iy1 > sh - 1) iy1 = sh - 1;
      if (ix1 < ix0 || iy1 < iy0) continue;
      var du = 1 / (x1 - x0 || 1), dv = 1 / (y1 - y0 || 1);
      for (var y = iy0; y <= iy1; y++) {
        var vv = (y - y0) * dv;
        if (vv < 0) vv = 0; else if (vv > 1) vv = 1;
        var row = ((vv * n1) | 0) * CUSH_SAMPLES;
        var p = y * sw;
        for (var x = ix0; x <= ix1; x++) {
          var uu = (x - x0) * du;
          if (uu < 0) uu = 0; else if (uu > 1) uu = 1;
          var t = tbl[row + ((uu * n1) | 0)];
          if (depthMul !== 1) t = Math.round(t * depthMul);
          // Little-endian RGBA: white keeps RGB, black clears it, alpha is |t|.
          buf[p + x] = t > 0 ? (((t << 24) | 0x00ffffff) >>> 0)
            : (((-t) << 24) >>> 0);
        }
      }
    }
    ictx.putImageData(img, 0, 0);
    ctx.save();
    ctx.imageSmoothingEnabled = true;
    ctx.drawImage(cvs, 0, 0, sw, sh, 0, 0, W, H);
    ctx.restore();
  }

  function scheduleTreemap() {
    if (S.tmPending) return;
    S.tmPending = true;
    var fired = false;
    function run() {
      if (fired) return;
      fired = true;
      S.tmPending = false;
      drawTreemap();
    }
    if (window.requestAnimationFrame) requestAnimationFrame(run);
    // requestAnimationFrame is paused while a tab is hidden (and in some
    // headless captures), which used to leave the chart at "0 tiles" until a
    // resize event woke it up. The timer draws within 60 ms regardless; the
    // `fired` guard makes the pair idempotent.
    setTimeout(run, 60);
  }

  // Chart export renders through the same draw path as the screen, into an
  // offscreen canvas at 2x. TM_TARGET is set only for the duration of that
  // synchronous draw, so every mode (blocks, iso, cushion, pie) exports itself
  // without a second renderer to keep in sync.
  var TM_TARGET = null;
  var TM_EXPORT_SCALE = 2;

  function drawTreemap() {
    var cv = TM_TARGET ? TM_TARGET.cv : $('treemap'), wrap = $('tm-wrap');
    if (!cv || !wrap) return;
    var W = TM_TARGET ? TM_TARGET.w : Math.floor(wrap.clientWidth);
    var H = TM_TARGET ? TM_TARGET.h : Math.floor(wrap.clientHeight);
    if (W < 8 || H < 8) {
      // The pane may still be collapsed at first lay-out. Retry a few times
      // instead of waiting for a resize; setPaneOpen() and the ResizeObserver
      // also call back in, so a hidden pane does not spin forever.
      if (!TM_TARGET && S.tmSizeTries < 6) {
        S.tmSizeTries++;
        setTimeout(scheduleTreemap, 120);
      }
      return;
    }
    S.tmSizeTries = 0;
    var dpr = TM_TARGET ? TM_TARGET.scale : Math.min(window.devicePixelRatio || 1, 2);
    if (cv.width !== Math.floor(W * dpr) || cv.height !== Math.floor(H * dpr)) {
      cv.width = Math.floor(W * dpr);
      cv.height = Math.floor(H * dpr);
    }
    var ctx = cv.getContext('2d');
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, W, H);

    var empty = $('tm-empty');
    var rects = [];
    S.tmTop = [];
    cv._rects = rects;
    cv._hit = null;
    cv._slices = null;
    cv._hub = null;
    cv._tmTiles = 0;
    cv._tmGrouped = 0;
    cv._tmSub = 0;
    cv._tmSubGrouped = 0;
    cv._labels = 0;
    syncTmExport();

    if (!S.tm) {
      if (empty) {
        empty.classList.remove('busy');
        empty.hidden = false;
        if (!S.ready) {
          var over = S.scan && (S.scan.state === 'cancelled' || S.scan.state === 'error');
          empty.textContent = over ? xlate('empty-no-scan', 'No scan yet')
            : xlate('tm-empty-wait', 'The map appears as soon as folder sizes are known');
        }
      }
      return;
    }

    var st = tmStyle();
    var root = S.tm;
    var allKids = tmChildren(root);

    if (!allKids.length) {
      if (empty) {
        empty.classList.remove('busy');
        empty.hidden = false;
        empty.textContent = S.focus && S.focus.errors
          ? xlate('estate-cant-read', 'Could not read this folder')
          : xlate('tm-empty-nochildren', 'This folder has no measurable children');
      }
      updateTmAlt(root, []);
      return;
    }
    if (empty) { empty.classList.remove('busy'); empty.hidden = true; }

    // The pie view is a different rendering of the same folder: one level, a
    // legend, and the same drill/keyboard model. It computes its own geometry
    // and returns before the squarified pass below.
    if (S.tmMode === 'rings') {
      drawRings(cv, ctx, W, H, st, root, allKids, rects);
      return;
    }
    if (S.tmMode === 'pie') {
      drawPieView(cv, ctx, W, H, st, root, allKids, rects);
      return;
    }

    var iso = S.tmMode === 'iso';
    var cushion = S.tmMode === 'cushion';
    var rootPath = root.path || pathOfNode(root) || root.name || '';
    // A 200 px canvas cannot afford 46 px tiles - it would fold the whole
    // folder into one aggregate. Scale the minimum to the canvas, while never
    // dipping below a size that can render a two-character label.
    var minW = W >= 380 ? TM_MIN_W : 30;
    var minH = H >= 300 ? TM_MIN_H : 18;

    // In the isometric view the squarified floor is the lower part of the
    // canvas and every block rises into a reserved headroom band, so a
    // full-height face never leaves the canvas and block heights stay exactly
    // proportional to size. The flat view lays out the whole canvas as before.
    var isoMax = iso ? clamp(Math.round(H * 0.42), 22, 110) : 0;
    var lay = aggregateLayout(allKids, 0, isoMax, W, H - isoMax, minW, minH, tmLeftOut(root, allKids));
    if (iso) {
      // Heights are linear in size and scaled to the largest block, so the
      // tallest child uses the whole reserved headroom and the rest scale
      // against it; a folder whose biggest child is only a fifth of the total
      // would otherwise waste 80% of the 3D budget.
      var isoMaxV = 0;
      for (var li = 0; li < lay.rects.length; li++) {
        var lv0 = lay.rects[li].d.node ? (lay.rects[li].d.node.size || 0) : (lay.rects[li].d.value || 0);
        if (lv0 > isoMaxV) isoMaxV = lv0;
      }
      for (var li2 = 0; li2 < lay.rects.length; li2++) {
        var lr = lay.rects[li2];
        var lv = lr.d.node ? (lr.d.node.size || 0) : (lr.d.value || 0);
        var lh = isoMaxV > 0 ? Math.round(isoMax * (lv / isoMaxV)) : 0;
        lr.lift = lv > 0 ? Math.max(2, clamp(lh, 0, isoMax)) : 0;
        lr.dx = lr.lift > 0 ? Math.max(1, Math.round(lr.lift * 0.45)) : 0;
      }
    }

    function tileRect(r, hue, depth, top) {
      // Drawn coordinates are the block's raised top face; px/py keep the
      // plan position on the floor for the wall geometry and hit bands.
      var fx = r.x + (r.dx || 0);
      var fy = r.y - (r.lift || 0);
      return {
        x: fx, y: fy, w: r.w, h: r.h, px: r.x, py: r.y,
        lift: r.lift || 0, dx: r.dx || 0,
        depth: depth, hue: hue,
        node: r.d.node, other: !!r.d.other, count: r.d.count || 0, value: r.d.value || 0,
        top: top || null,
        path: r.d.node ? joinPath(top ? top.path : rootPath, r.d.node.name) : (top ? top.path : rootPath),
        share: root.size ? ((r.d.node ? r.d.node.size : r.d.value) / root.size) * 100 : 0
      };
    }

    // Tiles are separated by the panel showing through, not by drawn lines.
    // Iso and Cushion keep square corners: walls and shading follow the edge.
    function drawTile(rec, paint) {
      rec.paint = paint;
      ctx.fillStyle = paint.fill;
      var gap = rec.w > 6 && rec.h > 6 ? 1 : 0.5;
      var w = Math.max(0, rec.w - gap * 2), hh = Math.max(0, rec.h - gap * 2);
      if (ctx.roundRect && !iso && !cushion) {
        ctx.beginPath();
        ctx.roundRect(rec.x + gap, rec.y + gap, w, hh, Math.min(rec.depth ? 3 : 6, w / 2, hh / 2));
        ctx.fill();
      } else {
        ctx.fillRect(rec.x + gap, rec.y + gap, w, hh);
      }
    }

    function drawOtherTile(rec) {
      ctx.fillStyle = st.other;
      ctx.fillRect(rec.x, rec.y, rec.w, rec.h);
      ctx.strokeStyle = st.otherLine;
      ctx.lineWidth = 1;
      ctx.setLineDash([3, 3]);
      ctx.strokeRect(rec.x + 0.5, rec.y + 0.5, Math.max(0, rec.w - 1), Math.max(0, rec.h - 1));
      ctx.setLineDash([]);
    }

    // Isometric side walls: the right wall runs from the floor edge up to the
    // top face, the front wall fills the band between the face's bottom edge
    // and the floor. Walls carry no text, so they use darkened shades of the
    // tile hue (or of the aggregate grey) rather than the label-safe fill.
    function drawWalls(rec) {
      if (!rec.lift) return;
      var x = rec.px, y = rec.py, w = rec.w, h = rec.h, L = rec.lift, dx = rec.dx;
      var front, side;
      if (rec.other) {
        side = shadeCss(st.other, 0.55);
        front = shadeCss(st.other, 0.78);
      } else {
        var top = tilePaint(st, rec.hue, 0, 0).fill;
        front = shadeCss(top, 0.72);
        side = shadeCss(top, 0.54);
      }
      ctx.fillStyle = side;
      ctx.beginPath();
      ctx.moveTo(x + w, y);
      ctx.lineTo(x + w + dx, y - L);
      ctx.lineTo(x + w + dx, y - L + h);
      ctx.lineTo(x + w, y + h);
      ctx.closePath();
      ctx.fill();
      ctx.fillStyle = front;
      ctx.beginPath();
      ctx.moveTo(x, y + h);
      ctx.lineTo(x + w, y + h);
      ctx.lineTo(x + w + dx, y - L + h);
      ctx.lineTo(x + dx, y - L + h);
      ctx.closePath();
      ctx.fill();
    }

    // Painter order for the raised blocks: upper rows first and right-to-left
    // within a row, so a face always paints over the blocks behind it.
    var drawOrder = [];
    for (var di = 0; di < lay.rects.length; di++) drawOrder.push({ r: lay.rects[di], i: di });
    if (iso) drawOrder.sort(function (a, b) { return (a.r.y - b.r.y) || (b.r.x - a.r.x); });

    // Colour follows the folder's rank, and the "smaller items" tile has none.
    var rankAt = {}, rank = 0;
    for (var ri = 0; ri < lay.rects.length; ri++) rankAt[ri] = lay.rects[ri].d.other ? -1 : rank++;

    var bands = [];
    for (var oi = 0; oi < drawOrder.length; oi++) {
      var pair = drawOrder[oi];
      var i = pair.i;
      var r = pair.r;
      if (r.w < 0.8 || r.h < 0.8) continue;
      var hue = rankAt[i];
      var rec = tileRect(r, hue, 0, null);
      rec.top = rec;
      if (iso) drawWalls(rec);
      if (rec.other) {
        drawOtherTile(rec);
        cv._tmGrouped += rec.count;
        cv._tmTiles++;
      } else {
        drawTile(rec, tilePaint(st, hue, 0, cushion ? st.cushionHi : 0));
        S.tmTop.push(rec);
        cv._tmTiles++;
      }
      rects.push(rec);

      // The walls belong to the same block: clicking a raised block's front or
      // right face must select it, so they join the hit list as thin bands
      // that resolve back to the block record.
      if (iso && rec.lift > 0) {
        bands.push({ x: rec.px, y: rec.py + rec.h - rec.lift, w: rec.w, h: rec.lift, hit: rec });
        bands.push({ x: rec.px + rec.w, y: rec.py - rec.lift, w: rec.dx, h: rec.h + rec.lift, hit: rec });
      }

      // ---- level 1: subdivide only tiles that can carry two readable rows.
      // In the isometric view the subdivision happens on the raised top face,
      // so the sub-tiles are flat and their coordinates already match what is
      // drawn and what hit-testing sees.
      if (!rec.other && rec.w >= TM_MIN_W * 2 && rec.h >= TM_MIN_H * 2 && rec.node.children) {
        var kids2 = tmChildren(rec.node).slice(0, 48);
        if (kids2.length) {
          var pad = rec.w > 140 && rec.h > 90 ? 3 : 2;
          // Reserve a title band above the child layout so the parent's name
          // never paints underneath its children's labels. 15 px carries the
          // name row; 30 px carries name plus size when the tile is tall.
          var headH = rec.h >= 64 ? 30 : 15;
          var innerH = rec.h - pad * 2 - headH;
          if (innerH >= minH) {
            rec.headerH = headH;
            var inner = aggregateLayout(kids2, rec.x + pad, rec.y + pad + headH,
              Math.max(0, rec.w - pad * 2), innerH, Math.max(28, minW - 8), minH, tmLeftOut(rec.node, kids2));
            for (var k = 0; k < inner.rects.length; k++) {
              var r2 = inner.rects[k];
              if (rects.length >= TM_MAX_RECTS) break;
              if (r2.w < 0.8 || r2.h < 0.8) continue;
              var rec2 = tileRect(r2, hue, 1, rec);
              if (rec2.other) drawOtherTile(rec2);
              else drawTile(rec2, tilePaint(st, hue, 1, cushion ? st.cushionHi : 0));
              rects.push(rec2);
              if (rec2.other) cv._tmSubGrouped += rec2.count;
              else cv._tmSub++;
            }
          }
        }
      }
    }
    cv._hit = bands.length ? rects.concat(bands) : null;

    // ---- cushion: one shaded pass over every tile, painted under the labels
    // so names stay crisp and keep the ink they were contrast-checked against.
    if (cushion) drawCushion(ctx, W, H, rects, st);

    // ---- labels: every tile that clears the minimum gets a readable name.
    // Drawing smallest-first keeps the biggest names on top if canvases clip.
    var ordered = rects.slice().sort(function (a, b) {
      return (a.w * a.h) - (b.w * b.h);
    });
    for (var q = 0; q < ordered.length; q++) {
      if (drawTileLabel(ctx, ordered[q], st)) cv._labels++;
    }

    // keyboard pick outline
    if (S.tmPick >= 0 && S.tmTop[S.tmPick]) {
      var p = S.tmTop[S.tmPick];
      ctx.strokeStyle = st.pick;
      ctx.lineWidth = 2;
      ctx.strokeRect(p.x + 1, p.y + 1, Math.max(0, p.w - 2), Math.max(0, p.h - 2));
    }

    updateTmMeta();
    updateTmAlt(root, rects.filter(function (r) { return r.depth === 0; }));
    syncTmExport();
  }

  // The export button exists exactly while there is a chart to export.
  function syncTmExport() {
    var b = $('tm-export');
    if (!b) return;
    var has = !!(S.tm && !S.live && tmChildren(S.tm).length);
    b.hidden = !has;
    b.disabled = !has;
    b.title = has
      ? xlatef('tip-tm-export-on', [TM_EXPORT_SCALE,
          Math.floor($('tm-wrap').clientWidth * TM_EXPORT_SCALE),
          Math.floor($('tm-wrap').clientHeight * TM_EXPORT_SCALE)],
          'Download this chart as a PNG at {0}× ({1}×{2} px)')
      : xlate('tip-tm-export-off', 'Nothing to export yet');
  }

  // A filename a person can recognise in a downloads folder: the scanned
  // folder's own name plus the chart mode, never the drive prefix or a path
  // separator.
  function tmExportName() {
    var raw = (S.scan && S.scan.path) || (S.root && (S.root.path || pathOfNode(S.root))) || 'scan';
    var s = String(raw).replace(/[\\/]+$/, '');

    var leaf = s.slice(Math.max(s.lastIndexOf('\\'), s.lastIndexOf('/')) + 1) || s;
    leaf = leaf.replace(/[^A-Za-z0-9._-]+/g, '-').replace(/^-+|-+$/g, '');
    if (!leaf) leaf = 'scan';
    return 'volundex-' + leaf.toLowerCase() + '-treemap-' + (S.tmMode || 'flat') + '.png';
  }

  // Render the chart offscreen at 2x and hand the PNG to the browser's
  // downloader. Nothing on the canvas comes from another origin, so toBlob()
  // is never blocked by tainting.
  function exportTreemapPng() {
    var wrap = $('tm-wrap'), cv = $('treemap');
    if (!S.tm || !wrap || !cv || !tmChildren(S.tm).length) {
      toast(xlate('toast-export-nothing', 'Nothing to export yet — finish a scan first'), 'bad');
      return;
    }
    var W = Math.floor(wrap.clientWidth), H = Math.floor(wrap.clientHeight);
    if (W < 8 || H < 8) { toast(xlate('toast-chart-too-small', 'The chart is too small to export'), 'bad'); return; }
    var off = document.createElement('canvas');
    TM_TARGET = { cv: off, w: W, h: H, scale: TM_EXPORT_SCALE };
    try {
      drawTreemap();
    } catch (e) {
      TM_TARGET = null;
      toast(xlatef('toast-chart-render-failed', [(e && e.message ? e.message : xlate('tip-unknown', 'unknown'))], 'Could not render the chart: {0}'), 'bad');
      return;
    }
    TM_TARGET = null;
    // The export draw rebuilt the hit-test arrays; repaint the visible canvas
    // so its rectangles and the keyboard pick outline are current again.
    scheduleTreemap();
    var name = tmExportName();
    function save(blob) {
      if (!blob) { toast(xlate('toast-chart-encode-failed', 'Could not encode the chart as PNG'), 'bad'); return; }
      var url = null;
      try { url = URL.createObjectURL(blob); } catch (e) { url = null; }
      if (!url) { toast(xlate('toast-download-prep-failed', 'Could not prepare the download'), 'bad'); return; }
      var a = document.createElement('a');
      a.href = url;
      a.download = name;
      a.rel = 'noopener';
      layout(a).display = 'none';
      document.body.appendChild(a);
      a.click();
      document.body.removeChild(a);
      setTimeout(function () { try { URL.revokeObjectURL(url); } catch (e) {} }, 8000);
      toast(xlatef('toast-png-saved', [name, off.width, off.height], 'Saved {0} · {1}×{2} px'), 'ok');
    }
    if (off.toBlob) off.toBlob(save, 'image/png');
    else {
      var durl = off.toDataURL('image/png');
      var bin = atob(durl.split(',')[1] || '');
      var bytes = new Uint8Array(bin.length);
      for (var i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
      save(new Blob([bytes], { type: 'image/png' }));
    }
  }

  function tmOtherLabel(rec) {
    if (!rec.count) return '…';            // loose files of a running scan
    return xlatef(rec.count === 1 ? 'tm-smaller-one' : 'tm-smaller-many', [fmtInt(rec.count)],
      rec.count === 1 ? '{0} smaller item' : '{0} smaller items');
  }

  function drawTileLabel(ctx, rec, st) {
    // An 11 px text row is ~13 px tall and starts at pad - 1: anything shorter
    // than 18 px cannot hold it without clipping the glyphs. Small tiles keep
    // their tooltip (tmHover) and the text alternative (#tm-alt) instead.
    if (rec.w < TM_MIN_W || rec.h < 18) return false;
    var pad = rec.depth ? 5 : 7;
    if (rec.w < 72) pad = 3;                 // narrow tiles spend the pixels on glyphs
    var maxW = rec.w - pad * 2;
    if (maxW < 12) return false;
    var isOther = rec.other;
    var name = isOther ? tmOtherLabel(rec) : (rec.node.name || '') + (rec.node.is_dir ? '\\' : '');
    ctx.save();
    ctx.beginPath();
    ctx.rect(rec.x + 1, rec.y + 1, Math.max(0, rec.w - 2), Math.max(0, rec.h - 2));
    ctx.clip();
    ctx.textBaseline = 'top';
    ctx.font = (rec.depth ? '11.5px ' : '600 12px ') + F_UI;
    ctx.fillStyle = isOther ? st.otherInk : rec.paint.ink;
    var label = fitTileName(ctx, name, maxW, !isOther && rec.node && !rec.node.is_dir);
    // A lone ellipsis is noise: a tile too narrow for two characters is drawn
    // unlabelled and still has its tooltip and text alternative.
    if (label.length < 2) { ctx.restore(); return false; }
    ctx.fillText(label, rec.x + pad, rec.y + pad - 1);
    // The size line needs a second 13 px row inside the tile. A subdivided
    // parent only offers it when it reserved the 30 px title band; otherwise
    // the name alone keeps clear of the child tiles.
    var roomForSize = rec.h >= 34 && (rec.headerH === undefined || rec.headerH >= 30);
    if (!rec.depth && roomForSize && maxW >= 40) {
      ctx.font = '12px ' + F_NUM;
      var size = isOther ? fmtBytes(rec.value) : fmtBytes(rec.node.size);
      ctx.fillText(ellipsize(ctx, size, maxW), rec.x + pad, rec.y + pad + 14);
    }
    ctx.restore();
    return true;
  }

  // Fit a label inside a tile: the full name first, then the stem without its
  // extension ("report.csv" -> "report") for files, and only then an ellipsis.
  // The rich tooltip and the #tm-alt text list always carry the full name.
  function fitTileName(ctx, name, maxW, allowStem) {
    name = String(name || '');
    if (ctx.measureText(name).width <= maxW) return name;
    if (allowStem) {
      var dot = name.lastIndexOf('.');
      if (dot > 0 && dot < name.length - 1) {
        var stem = name.slice(0, dot);
        if (stem.length >= 2 && ctx.measureText(stem).width <= maxW) return stem;
      }
    }
    return ellipsize(ctx, name, maxW);
  }

  function ellipsize(ctx, text, maxW) {
    if (maxW < 8) return '';
    text = String(text || '');
    if (ctx.measureText(text).width <= maxW) return text;
    var lo = 1, hi = text.length;
    while (lo < hi) {
      var mid = (lo + hi) >> 1;
      if (ctx.measureText(text.slice(0, mid) + '…').width <= maxW) lo = mid + 1;
      else hi = mid;
    }
    return text.slice(0, Math.max(1, lo - 1)) + '…';
  }

  // Darken a parsed CSS colour to a flat rgb() string, for isometric walls
  // and other textless geometry that sits behind the label-safe fill.
  function shadeCss(cstr, f) {
    var c = parseCssColor(cstr);
    return 'rgb(' + Math.round(c.r * f) + ', ' + Math.round(c.g * f) + ', ' + Math.round(c.b * f) + ')';
  }

  // ======================================================= pie / bar view
  // The pie and its bar-list fallback draw the same one level the treemap
  // shows: the measurable children of the treemap root. Legend rows (or bar
  // rows) are stored as plain rects, so the treemap's hit-testing, keyboard
  // neighbour search, tooltip and text alternative all keep working; the pie
  // wedges are tested separately by angle.
  function drawPieView(cv, ctx, W, H, st, root, kids, rects) {
    var total = root.size || 0;
    var rootPath = root.path || pathOfNode(root) || root.name || '';
    var bars = kids.length > PIE_MAX_SLICES;

    if (bars) {
      drawBarList(cv, ctx, W, H, st, root, kids, rects, rootPath);
      updateTmMeta();
      updateTmAlt(root, S.tmTop.slice());
      return;
    }

    // ---- layout: pie on the left, legend on the right; a narrow canvas
    // stacks the legend under the pie so the rows always exist for keyboard
    // and screen-reader users.
    var side = W >= 320;
    var pieD = side ? Math.min(H - 16, W * 0.46) : Math.min(W - 20, Math.round(H * 0.5));
    var cx, cy, r;
    var legX, legY, legW;
    if (side) {
      pieD = Math.max(48, Math.min(pieD, H - 16));
      cx = Math.round(10 + pieD / 2);
      cy = Math.round(H / 2);
      r = Math.round(pieD / 2);
      legX = 10 + pieD + 10;
      legY = 8;
      legW = Math.max(200, W - legX - 8);
    } else {
      pieD = Math.max(40, pieD);
      cx = Math.round(W / 2);
      cy = Math.round(6 + pieD / 2);
      r = Math.round(pieD / 2);
      legX = 8;
      legY = Math.round(pieD + 12);
      legW = W - 16;
    }

    // Donut: the hole carries the folder's own total, and the annulus test
    // keeps clicks in the middle from landing on a slice.
    var r0 = Math.round(r * 0.48);
    var a0 = -Math.PI / 2;
    var slices = [];
    ctx.lineWidth = 1;
    for (var i = 0; i < kids.length; i++) {
      var kid = kids[i];
      var frac = total > 0 ? (kid.size || 0) / total : 0;
      var a1 = a0 + frac * Math.PI * 2;
      var fill = tilePaint(st, i, 0, 0).fill;
      ctx.beginPath();
      ctx.moveTo(cx + Math.cos(a0) * r0, cy + Math.sin(a0) * r0);
      ctx.arc(cx, cy, r, a0, a1);
      ctx.arc(cx, cy, r0, a1, a0, true);
      ctx.closePath();
      ctx.fillStyle = fill;
      ctx.fill();
      ctx.strokeStyle = st.panel;
      ctx.lineWidth = 2;
      ctx.stroke();
      slices.push({
        slice: true, row: i, cx: cx, cy: cy, r: r, r0: r0, a0: a0, a1: a1,
        node: kid, value: kid.size || 0, count: 0, other: false, depth: 0,
        path: joinPath(rootPath, kid.name), share: frac * 100,
        x: cx - r, y: cy - r, w: r * 2, h: r * 2, hue: i
      });
      a0 = a1;
    }
    cv._slices = slices;

    // centre label: what the ring describes
    ctx.fillStyle = st.ink;
    ctx.textBaseline = 'middle';
    ctx.textAlign = 'center';
    ctx.font = '600 12px ' + F_UI;
    var leaf = String(root.name || root.path || '').replace(/[\\/]$/, '');
    leaf = leaf.slice(leaf.lastIndexOf('\\') + 1) || xlate('root-label', '(root)');
    ctx.fillText(ellipsize(ctx, leaf, r0 * 1.4), cx, cy - 6);
    ctx.font = '12px ' + F_NUM;
    ctx.fillStyle = st.muted;
    ctx.fillText(ellipsize(ctx, fmtBytes(total), r0 * 1.5), cx, cy + 8);
    ctx.textAlign = 'left';
    ctx.textBaseline = 'top';

    // ---- legend rows: the keyboard and screen-reader surface
    var n = kids.length;
    var rowH = clamp(Math.floor((H - legY - 6) / Math.max(1, n)), 18, 28);
    var legRows = Math.max(1, Math.min(n, Math.floor((H - legY - 4) / rowH)));
    ctx.font = '12px ' + F_UI;
    for (var j = 0; j < legRows; j++) {
      var kid2 = kids[j];
      var y = legY + j * rowH;
      var rec = {
        x: legX, y: y, w: legW, h: rowH, depth: 0,
        hue: j, node: kid2, other: false, count: 0,
        value: kid2.size || 0, top: null, px: legX, py: y, lift: 0, dx: 0,
        path: joinPath(rootPath, kid2.name),
        share: total > 0 ? ((kid2.size || 0) / total) * 100 : 0
      };
      rec.top = rec;
      drawLegendRow(ctx, rec, st);
      rects.push(rec);
      S.tmTop.push(rec);
      cv._tmTiles++;
    }
    if (legRows < n) {
      ctx.fillStyle = st.dim;
      ctx.font = '12px ' + F_NUM;
      ctx.fillText(xlatef('tm-more-view', [n - legRows], '… {0} more in the treemap view'), legX, legY + legRows * rowH);
    }

    // keyboard pick outline on the legend row
    if (S.tmPick >= 0 && S.tmTop[S.tmPick]) {
      var p = S.tmTop[S.tmPick];
      ctx.strokeStyle = st.pick;
      ctx.lineWidth = 2;
      ctx.strokeRect(p.x + 1, p.y + 1, Math.max(0, p.w - 2), Math.max(0, p.h - 2));
    }

    updateTmMeta();
    updateTmAlt(root, S.tmTop.slice());
  }

  function isPicked(rec) {
    return S.tmPick >= 0 && S.tmTop[S.tmPick] === rec;
  }

  function drawLegendRow(ctx, rec, st) {
    var mid = rec.y + rec.h / 2 + 0.5;
    var hot = S.tmHover && S.tmHover.path === rec.path;
    if (hot || isPicked(rec)) {
      ctx.fillStyle = hot ? st.hover : st.sel;
      ctx.beginPath();
      if (ctx.roundRect) ctx.roundRect(rec.x, rec.y, rec.w, rec.h, 7); else ctx.rect(rec.x, rec.y, rec.w, rec.h);
      ctx.fill();
    }
    ctx.fillStyle = rec.other ? st.other : tilePaint(st, rec.hue, 0, 0).fill;
    ctx.beginPath();
    if (ctx.roundRect) ctx.roundRect(rec.x + 7, mid - 5.5, 10, 10, 3); else ctx.rect(rec.x + 7, mid - 5.5, 10, 10);
    ctx.fill();
    ctx.textBaseline = 'middle';
    ctx.textAlign = 'right';
    ctx.font = '13px ' + F_NUM;
    ctx.fillStyle = st.muted;
    var txt = fmtBytes(rec.value);
    var right = rec.x + rec.w - 7;
    ctx.fillText(txt, right, mid);
    var tx = rec.x + 25, nameW = right - ctx.measureText(txt).width - 10 - tx;
    ctx.textAlign = 'left';
    ctx.font = '12.5px ' + F_UI;
    ctx.fillStyle = st.ink;
    if (nameW > 16) ctx.fillText(ellipsize(ctx, rec.other ? tmOtherLabel(rec) : (rec.node.name || ''), nameW), tx, mid);
    ctx.textBaseline = 'top';
  }

  // ============================================================== ring view
  // The disk as a trunk section: the folder itself is the pith, each ring
  // outwards is one level deeper, and an arc is as wide as its share. It is
  // also Volundex's mark, drawn from real data. The list beside it names the top
  // level and is what the keyboard and the text alternative work with.
  var RING_EDGE = [0.31, 0.56, 0.76, 0.90, 1.0];
  var RING_MIN_PX = 2.5;

  function ringPath(ctx, cx, cy, r0, r1, a0, a1) {
    ctx.beginPath();
    ctx.arc(cx, cy, r1, a0, a1);
    ctx.arc(cx, cy, r0, a1, a0, true);
    ctx.closePath();
  }

  function drawRings(cv, ctx, W, H, st, root, kids, rects) {
    var total = root.size || 0;
    var rootPath = root.path || pathOfNode(root) || root.name || '';
    var ROW = 27;

    // ---- layout: list on the right, or below on a narrow canvas
    var side = W >= 380 && H <= W * 1.1;
    var D, cx, cy, legX, legY, legW, legH;
    if (side) {
      D = Math.max(90, Math.min(H - 16, W * 0.60, W - 170));
      cx = 10 + D / 2; cy = H / 2;
      legX = 10 + D + 12; legW = W - legX - 8;
    } else {
      D = Math.max(90, Math.min(W - 20, H > 260 ? H - 16 - ROW * 3 : H - 12));
      cx = W / 2; cy = 8 + D / 2;
      legX = 8; legW = W - 16;
    }
    var R = D / 2;

    // A new folder opens like a fan, once. Export and reduced motion skip it.
    var k = 1;
    if (!TM_TARGET && !reducedMotion() && S.tmBorn) {
      k = clamp((Date.now() - S.tmBorn) / 460, 0, 1);
      if (k < 1) setTimeout(scheduleTreemap, 0);
      k = 1 - Math.pow(1 - k, 3);
    }

    var slices = [];
    cv._slices = slices;
    function arc(node, level, a0, a1, hue, topIdx, path, other, count, value) {
      var r0 = R * RING_EDGE[level] + 1, r1 = R * RING_EDGE[level + 1] - 0.5;
      // Equal gaps at every radius: the angle that 1 px takes at mid-ring.
      var half = Math.min((a1 - a0) / 3, 0.9 / ((r0 + r1) / 2));
      var s = {
        slice: true, row: topIdx, cx: cx, cy: cy, r: r1, r0: r0, a0: a0, a1: a1,
        node: node, other: !!other, count: count || 0, value: value, depth: level,
        path: path, share: total > 0 ? value / total * 100 : 0, hue: hue, top: null,
        x: cx - r1, y: cy - r1, w: r1 * 2, h: r1 * 2
      };
      ringPath(ctx, cx, cy, r0, r1, a0 + half, a1 - half);
      ctx.fillStyle = other ? st.other : tilePaint(st, hue, level, 0).fill;
      ctx.fill();
      var h = S.tmHover;
      if (h && h.slice && h.path === path && h.value === value && h.depth === level) {
        ctx.fillStyle = 'rgba(255, 255, 255, 0.22)';
        ctx.fill();
      }
      slices.push(s);
      return s;
    }
    function grow(parent, level, a0, a1, hue, topIdx, parentPath) {
      var list = level ? tmChildren(parent) : kids;
      var base = parent.size || 0;
      if (!base || level >= RING_EDGE.length - 1) return;
      var rOut = R * RING_EDGE[level + 1];
      var at = a0, rest = 0, restN = 0;
      for (var i = 0; i < list.length; i++) {
        var n = list[i];
        var span = (a1 - a0) * Math.min(1, n.size / base);
        // Sorted by size: once one arc is too thin to see, all that follow are.
        if (restN || span * rOut < RING_MIN_PX || at + span > a1 + 1e-6) { rest += n.size; restN++; continue; }
        var h = level ? hue : n._hue === undefined ? i : n._hue;
        var idx = level ? topIdx : S.tmTop.length;
        var path = joinPath(parentPath, n.name);
        var s = arc(n, level, at, at + span, h, idx, path, false, 0, n.size);
        if (!level) {
          var rec = {
            x: 0, y: 0, w: 0, h: 0, px: 0, py: 0, lift: 0, dx: 0, depth: 0, hue: h,
            node: n, other: false, count: 0, value: n.size, top: null, path: path, share: s.share, arc: s
          };
          rec.top = rec;
          S.tmTop.push(rec);
          cv._tmTiles++;
        } else cv._tmSub++;
        s.top = S.tmTop[idx] || null;
        if (n.is_dir && n.children) grow(n, level + 1, at, at + span, h, idx, path);
        at += span;
      }
      var out = tmLeftOut(parent, list);
      rest += out.size;
      restN += out.count;
      if (rest > 0) {
        var w = Math.min(a1 - at, (a1 - a0) * rest / base);
        if (!level) cv._tmGrouped += restN; else cv._tmSubGrouped += restN;
        if (w * rOut >= 1) arc(null, level, at, at + w, -1, topIdx, parentPath, true, restN, rest).top = S.tmTop[topIdx] || null;
      }
    }
    grow(root, 0, -Math.PI / 2, -Math.PI / 2 + Math.PI * 2 * k, -1, -1, rootPath);

    // ---- the pith: what the rings describe. Clicking it goes one folder up.
    var rHub = R * RING_EDGE[0] - 3;
    cv._hub = { cx: cx, cy: cy, r: rHub };
    var num = Math.min(30, rHub * 0.5), sizeTxt = fmtBytes(total);
    ctx.font = '600 ' + num + 'px ' + F_NUM;
    num = Math.max(9, num * Math.min(1, rHub * 1.72 / ctx.measureText(sizeTxt).width));
    ctx.textAlign = 'center';
    ctx.textBaseline = 'alphabetic';
    ctx.fillStyle = st.ink;
    ctx.font = '600 ' + num.toFixed(1) + 'px ' + F_NUM;
    ctx.fillText(sizeTxt, cx, cy + num * (rHub > 34 ? 0.16 : 0.36));
    ctx.font = '12px ' + F_UI;
    ctx.fillStyle = st.muted;
    var leaf = String(root.name || root.path || '').replace(/[\\/]+$/, '');
    leaf = leaf.slice(Math.max(leaf.lastIndexOf('\\'), leaf.lastIndexOf('/')) + 1) || xlate('root-label', '(root)');
    if (rHub > 34) ctx.fillText(ellipsize(ctx, leaf, rHub * 1.55), cx, cy + num * 0.16 + 17);
    ctx.textAlign = 'left';
    ctx.textBaseline = 'top';

    // ---- the list
    var n = S.tmTop.length, j, t;
    legH = side ? H - 12 : H - (cy + R) - 12;
    var room = Math.max(0, Math.floor(legH / ROW));
    var shown = Math.min(n, room);
    if (shown < n && shown > 0 && side) shown--;                 // room for the "more" line
    legY = side ? Math.max(6, Math.round((H - Math.min(room, n) * ROW) / 2)) : cy + R + 8;
    for (j = 0; j < n; j++) {
      t = S.tmTop[j];
      if (j < shown && legW >= 90) {
        t.x = legX; t.y = legY + j * ROW; t.w = legW; t.h = ROW; t.px = t.x; t.py = t.y;
        drawLegendRow(ctx, t, st);
        rects.push(t);
      } else {
        // No row: the keyboard still finds it, at the middle of its arc.
        var mid = (t.arc.a0 + t.arc.a1) / 2, rm = (t.arc.r + t.arc.r0) / 2;
        t.w = t.h = 12;
        t.x = t.px = cx + Math.cos(mid) * rm - 6;
        t.y = t.py = cy + Math.sin(mid) * rm - 6;
      }
    }
    var left = n - shown + cv._tmGrouped;
    if (side && left > 0 && legW >= 90) {
      ctx.font = '12px ' + F_UI;
      ctx.fillStyle = st.dim;
      ctx.textBaseline = 'middle';
      ctx.fillText(ellipsize(ctx, xlatef(left === 1 ? 'tm-smaller-one' : 'tm-smaller-many', [fmtInt(left)], '{0} smaller items'), legW - 32),
        legX + 25, legY + shown * ROW + ROW / 2);
      ctx.textBaseline = 'top';
    }

    if (S.tmPick >= 0 && S.tmTop[S.tmPick]) {
      var p = S.tmTop[S.tmPick].arc;
      ringPath(ctx, cx, cy, p.r0 - 1, R, p.a0, p.a1);
      ctx.strokeStyle = st.pick;
      ctx.lineWidth = 2;
      ctx.stroke();
    }
    updateTmMeta();
    updateTmAlt(root, S.tmTop.slice());
    syncTmExport();
  }

  function tmHubHit(ev) {
    var cv = $('treemap'), hub = cv && cv._hub;
    if (!hub) return false;
    var r = cv.getBoundingClientRect();
    return Math.hypot(ev.clientX - r.left - hub.cx, ev.clientY - r.top - hub.cy) <= hub.r;
  }

  // More than 12 slices: a ring of 13+ wedges cannot be labelled, so the same
  // information degrades to a bounded bar list — every row a drill target.
  function drawBarList(cv, ctx, W, H, st, root, kids, rects, rootPath) {
    var total = root.size || 0;
    var rowH = 28;
    var maxRows = Math.max(1, Math.min(kids.length, Math.floor((H - 20) / rowH)));
    var max = kids.length ? kids[0].size || 1 : 1;
    var noteH = kids.length > maxRows ? 13 : 0;
    var listY = 4;

    for (var i = 0; i < maxRows; i++) {
      var kid = kids[i];
      var y = listY + i * rowH;
      var rec = {
        x: 2, y: y, w: W - 4, h: rowH, depth: 0,
        hue: i, node: kid, other: false, count: 0,
        value: kid.size || 0, top: null, px: 2, py: y, lift: 0, dx: 0,
        path: joinPath(rootPath, kid.name),
        share: total > 0 ? ((kid.size || 0) / total) * 100 : 0
      };
      rec.top = rec;
      drawBarRow(ctx, rec, st, max);
      rects.push(rec);
      S.tmTop.push(rec);
      cv._tmTiles++;
    }
    if (noteH) {
      ctx.fillStyle = st.dim;
      ctx.font = '12px ' + F_NUM;
      ctx.textBaseline = 'top';
      ctx.fillText(xlatef('tm-more-pie', [kids.length - maxRows],
          '… {0} more below the pie limit — drill into a folder to see them'), 6, listY + maxRows * rowH + 1);
    }

    if (S.tmPick >= 0 && S.tmTop[S.tmPick]) {
      var p = S.tmTop[S.tmPick];
      ctx.strokeStyle = st.pick;
      ctx.lineWidth = 2;
      ctx.strokeRect(p.x + 1, p.y + 1, Math.max(0, p.w - 2), Math.max(0, p.h - 2));
    }
  }

  function drawBarRow(ctx, rec, st, max) {
    drawLegendRow(ctx, rec, st);
    var y = rec.y + rec.h - 4, w = rec.w - 32;
    ctx.fillStyle = st.track;
    ctx.fillRect(rec.x + 25, y, w, 3);
    ctx.fillStyle = tilePaint(st, rec.hue, 0, 0).fill;
    ctx.fillRect(rec.x + 25, y, Math.max(1, Math.round(w * clamp(rec.value / (max || 1), 0, 1))), 3);
  }

  function pieSliceHit(s, x, y) {
    if (!s || !s.slice) return false;
    var dx = x - s.cx, dy = y - s.cy;
    var d = Math.sqrt(dx * dx + dy * dy);
    if (d > s.r || d < s.r0) return false;
    var ang = Math.atan2(dy, dx);
    while (ang < s.a0) ang += Math.PI * 2;
    return ang <= s.a1;
  }

  function updateTmAlt(root, drawn) {
    var alt = $('tm-alt'), desc = $('tm-desc'), cv = $('treemap'), wrap = $('tm-wrap');
    // A preview that changes twice a second must not be read out each time.
    if (!alt || S.live) return;
    var total = root.size || 1;
    var list = drawn.slice().sort(function (a, b) { return b.w * b.h - a.w * a.h; });
    var pick = S.tmPick >= 0 ? S.tmTop[S.tmPick] : null;
    var focusLine = pick ? tmFocusLine(pick) : '';
    var viewDesc = xlatef('tm-aria-main', [tmKindWord(), (root.path || root.name), fmtInt(S.tmTop.length), tmUnitWord(S.tmTop.length), fmtBytes(root.size)]) +
      (cv && cv._tmGrouped ? xlatef('tm-aria-grouped', [fmtInt(cv._tmGrouped)]) : '');
    // The tile list is the stable per-view text alternative. Rebuilding
    // it only when the view changes keeps it out of the arrow-key announcement
    // path; #tm-desc carries the per-focus messages.
    var altKey = [root.id, root.path || root.name || '', S.tmMode, S.tmTop.length,
      drawn.length, (cv && cv._tmGrouped) || 0, total, locale].join('|');
    if (alt._key !== altKey) {
      alt._key = altKey;
      alt.textContent = '';
      list.slice(0, 40).forEach(function (r) {
        var name = r.other ? tmOtherLabel(r) : (r.node.name || '') + (r.node.is_dir ? '\\' : '');
        var size = r.other ? r.value : r.node.size;
        var li = el('li', null, name + ' — ' + fmtBytes(size) + ' (' +
          fmtPct((size / total) * 100) + ')' + (r.path ? ' · ' + r.path : ''));
        alt.appendChild(li);
      });
    }
    if (desc) {
      var top = S.tmTop.slice().sort(function (a, b) { return b.w * b.h - a.w * a.h; })[0] ||
        list.filter(function (r) { return !r.other; })[0];
      var nextDesc;
      if (!top && S.focus && S.focus.errors) {
        nextDesc = xlate('estate-cant-read', 'Could not read this folder') + '. ' + nodeErrText(S.focus.errors);
      } else if (focusLine) {
        nextDesc = focusLine + '.' + (pick.path ? ' ' + pick.path : '');
      } else {
        nextDesc = viewDesc +
          (top ? xlatef('tm-desc-largest', [top.node.name, fmtPct(top.share)]) : xlate('tm-desc-largest-none', '. No block large enough to rank yet')) +
          xlate('tm-aria-hint-out', '. Use Tab to reach the chart, arrow keys to move, Enter to zoom into a folder, Space to select it and Escape to zoom out.');
      }
      // A redraw must not re-announce an unchanged live region.
      if (desc.textContent !== nextDesc) desc.textContent = nextDesc;
    }
    // The focusable wrapper carries the interactive label and hints; the
    // canvas inside keeps a stable view-level alternative for role="img".
    if (cv) cv.setAttribute('aria-label', viewDesc);
    var host = wrap || cv;
    if (host) {
      host.setAttribute('aria-label', focusLine
        ? xlatef('tm-aria-focus', [tmKindWord(), tmPickWord(), focusLine])
        : viewDesc + xlate('tm-aria-hint', '. Use Tab to reach the chart, arrow keys to move, Enter to zoom into a folder, Space to select it.'));
    }
  }

  // One honest name per view, reused by the live region, the canvas label and
  // the meta line: pie charts say so, isometric and cushioned blocks say so.
  function tmKindWord() {
    if (S.tmMode === 'rings') return xlate('tm-kind-rings', 'Ring chart');
    if (S.tmMode === 'pie') return (S.tm && cvHasSlices()) ? xlate('tm-kind-pie', 'Pie chart') : xlate('tm-kind-bar', 'Bar list');
    if (S.tmMode === 'iso') return xlate('tm-kind-iso', 'Isometric treemap');
    if (S.tmMode === 'cushion') return xlate('tm-kind-cushion', 'Cushioned treemap');
    return xlate('pane-treemap', 'Treemap');
  }
  function tmUnitWord(n) {
    if (S.tmMode === 'pie' || S.tmMode === 'rings')
      return cvHasSlices() ? xlatef('tm-unit-slices', [n], '{0|slice|slices}') : xlatef('tm-unit-rows', [n], '{0|row|rows}');
    if (S.tmMode === 'iso') return xlatef('tm-unit-blocks', [n], '{0|block|blocks}');
    return xlatef('tm-unit-tiles', [n], '{0|tile|tiles}');
  }
  function cvHasSlices() {
    var cv = $('treemap');
    return !!(cv && cv._slices && cv._slices.length);
  }

  function tmHit(x, y) {
    var cv = $('treemap');
    var rects = (cv._hit || cv._rects || []);
    var best = null, bestArea = Infinity;
    for (var i = 0; i < rects.length; i++) {
      var r = rects[i];
      if (x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h) {
        var area = r.w * r.h;
        if (area < bestArea) { bestArea = area; best = r; }
      }
    }
    // Wedges sit on top of the legend's empty half, so test them first and
    // resolve wall bands back to the block they belong to.
    var slices = cv._slices || [];
    for (var j = 0; j < slices.length; j++) {
      if (pieSliceHit(slices[j], x, y)) return slices[j];
    }
    if (best && best.hit) return best.hit;
    return best;
  }

  function tmHover(ev) {
    var cv = $('treemap');
    if (!cv || S.live || ctxOpen()) return;
    var r = cv.getBoundingClientRect();
    var x = ev.clientX - r.left, y = ev.clientY - r.top;
    var hit = tmHit(x, y);
    var was = S.tmHover;
    if (!hit) {
      hideRichTip();
      S.tmHover = null;
      layout(cv).cursor = tmHubHit(ev) && S.tmRoot > 0 ? 'zoom-out' : 'default';
      if (was && S.tmMode === 'rings') scheduleTreemap();
      return;
    }
    if (S.tmMode === 'rings' && (!was || was.path !== hit.path || was.value !== hit.value)) scheduleTreemap();
    layout(cv).cursor = hit.other ? 'help' : (hit.node.is_dir ? 'zoom-in' : 'pointer');
    S.tmHover = hit;
    // The tooltip hangs off the pointer, not the tile: a full-width tile would
    // otherwise push its own description off the bottom of the chart.
    var at = { left: ev.clientX, top: ev.clientY, bottom: ev.clientY, right: ev.clientX };
    var spec = hit.other ? tipSpecForOther(hit) : tipSpecForNode(hit.node, hit.path);
    if (hit.share !== undefined && hit.share !== null) spec.pct = hit.share;
    showRichTip(spec, at);
  }

  // One sentence for both #tm-desc (role=status, announces focus changes) and
  // the canvas aria-label (re-read when a screen reader revisits the image).
  // Returns '' for a node with no label so nothing meaningless is announced.
  function tmFocusLine(rec) {
    if (!rec) return '';
    var name = rec.other ? tmOtherLabel(rec) : (rec.node && rec.node.name ? rec.node.name : '');
    if (!name) return '';
    var size = rec.other ? rec.value : rec.node.size;
    return xlatef('tm-focus-line', [name, fmtBytes(size), fmtPct(rec.share)]);
  }

  function tmPickWord() {
    return (S.tmPick >= 0 && S.tmSelected === S.tmPick) ? xlate('tm-pick-selected', 'selected') : xlate('tm-pick-focused', 'focused on');
  }

  function tmSpeak(rec) {
    var line = tmFocusLine(rec);
    if (!line) return;
    var desc = $('tm-desc');
    if (desc) {
      var msg = line + '.' + (rec.path ? ' ' + rec.path : '');
      if (desc.textContent !== msg) desc.textContent = msg;
    }
    var host = $('tm-wrap') || $('treemap');
    if (host) host.setAttribute('aria-label', xlatef('tm-aria-focus', [tmKindWord(), tmPickWord(), line]));
  }

  function tableIndexOf(id) {
    var items = tableList.items || [];
    for (var i = 0; i < items.length; i++) if (items[i].id === id) return i;
    return -1;
  }

  function selectFromTreemap(hit) {
    if (!hit || hit.other) return;
    var item = S.byId[hit.node.id] || hit.node;
    // Depth-one tiles may not be direct children of the shown folder. In that
    // case select the top-level block they belong to so the table highlight is
    // always meaningful.
    var sel = item;
    var idx = tableIndexOf(item.id);
    if (idx < 0 && hit.top) { sel = hit.top.node; idx = tableIndexOf(sel.id); }
    selectRow(sel);
    if (idx >= 0) tableList.scrollToIndex(idx);
    // A wedge maps to its legend row; a block or row maps to itself.
    var pick = hit.slice ? hit.row : S.tmTop.indexOf(hit.top || hit);
    S.tmPick = pick >= 0 ? pick : 0;
    S.tmSelected = S.tmPick;
    tmSpeak(hit);
    scheduleTreemap();
  }

  function tmNeighbour(i, key) {
    var cur = S.tmTop[i];
    if (!cur) return 0;
    var cx = cur.x + cur.w / 2, cy = cur.y + cur.h / 2;
    var best = -1, bestScore = Infinity;
    for (var j = 0; j < S.tmTop.length; j++) {
      if (j === i) continue;
      var r = S.tmTop[j];
      var dx = (r.x + r.w / 2) - cx;
      var dy = (r.y + r.h / 2) - cy;
      var primary, perp;
      if (key === 'ArrowRight') { if (dx <= 0.5) continue; primary = dx; perp = Math.abs(dy); }
      else if (key === 'ArrowLeft') { if (dx >= -0.5) continue; primary = -dx; perp = Math.abs(dy); }
      else if (key === 'ArrowDown') { if (dy <= 0.5) continue; primary = dy; perp = Math.abs(dx); }
      else { if (dy >= -0.5) continue; primary = -dy; perp = Math.abs(dx); }
      var score = primary + perp * 1.7;
      if (score < bestScore) { bestScore = score; best = j; }
    }
    return best >= 0 ? best : i;
  }

  function tmKey(ev) {
    if (S.live) return;
    if (!S.tmTop.length) {
      if (ev.key === 'Escape') { tmUp(); ev.preventDefault(); }
      return;
    }
    var i = S.tmPick;
    var next = i;
    switch (ev.key) {
      case 'ArrowRight': case 'ArrowLeft': case 'ArrowDown': case 'ArrowUp':
        // Round charts have a next and a previous piece; blocks have sides.
        if (i < 0) next = 0;
        else if (S.tmMode === 'rings' || S.tmMode === 'pie') {
          var n = S.tmTop.length;
          next = (i + (ev.key === 'ArrowRight' || ev.key === 'ArrowDown' ? 1 : n - 1)) % n;
        } else next = tmNeighbour(i, ev.key);
        break;
      case 'Home': next = 0; break;
      case 'End': next = S.tmTop.length - 1; break;
      case 'Enter':
        if (i >= 0) {
          var pick = S.tmTop[i];
          if (pick.node.is_dir) {
            var name = pick.node.name || xlate('this-folder', 'this folder');
            drillTreemap(pick.node.id, pick);
            var desc = $('tm-desc');
            if (desc) desc.textContent = xlatef('tm-zoomed', [name], 'Zoomed into {0}. Escape or the Up button returns.');
          } else {
            selectFromTreemap(pick);
          }
          ev.preventDefault();
        }
        return;
      case ' ':
        if (i >= 0) { selectFromTreemap(S.tmTop[i]); ev.preventDefault(); }
        return;
      case 'Escape': tmUp(); ev.preventDefault(); return;
      default: return;
    }
    ev.preventDefault();
    S.tmPick = clamp(next, 0, S.tmTop.length - 1);
    S.tmSelected = -1;
    var hit = S.tmTop[S.tmPick];
    if (hit) {
      var idx = tableIndexOf(hit.node.id);
      selectRow(S.byId[hit.node.id] || hit.node);
      if (idx >= 0) tableList.scrollToIndex(idx);
      tmSpeak(hit);
    }
    scheduleTreemap();
  }
  // ------------------------------------------------------------------- crumb
  function ancestorChain(node) {
    var chain = [];
    var cur = node;
    var guard = 0;
    chain.push(cur);
    while (guard++ < 128) {
      var p = S.parentOf[cur.id];
      if (p === undefined) break;
      var parent = S.byId[p];
      if (!parent) break;
      chain.push(parent);
      if (p === 0) break;
      cur = parent;
    }
    chain.reverse();
    return chain;
  }

  function renderCrumb() {
    var box = $('crumb');
    if (!box) return;
    box.textContent = '';
    if (!S.focus) return;
    var chain = ancestorChain(S.focus);
    if (!chain.length || chain[0].id !== 0) chain = [S.focus];
    chain.forEach(function (n, i) {
      if (i) box.appendChild(el('span', 'csep', '\\'));
      var b = el('button', 'cseg' + (i === chain.length - 1 ? ' last' : ''),
        n.id === 0 ? scanTabName(n.name, n.name || xlate('root-label', '(root)')) : n.name);
      b.type = 'button';
      b.title = n.path || pathOfNode(n);
      b.addEventListener('click', function () {
        if (S.focus && n.id === S.focus.id) return;
        selectTreeNode(n.id, { immediate: true });
      });
      box.appendChild(b);
    });
    box.title = S.focus.path || pathOfNode(S.focus);
  }

  // The treemap breadcrumb follows the drill root, not the table's folder, so
  // zooming in the treemap never lies about what the canvas is showing.
  function renderTmCrumb() {
    var box = $('tm-crumb'), up = $('tm-up');
    if (!box) return;
    box.textContent = '';
    var focusId = S.focus ? S.focus.id : -1;
    var rootId = S.tmRoot >= 0 ? S.tmRoot : focusId;
    var node = S.byId[rootId] || (S.focus && S.focus.id === rootId ? S.focus : null);
    if (up) up.title = (rootId >= 0 && rootId !== focusId) ? xlate('tm-up-title-zoom', 'Up one level in the treemap') : xlate('tm-up-title-parent', 'Parent folder');
    if (!node) return;
    var chain = ancestorChain(node);
    if (!chain.length || chain[0].id !== 0) chain = [node];
    var shown = chain;
    if (chain.length > 3) shown = [null].concat(chain.slice(-3));
    shown.forEach(function (n, i) {
      if (i) box.appendChild(el('span', 'csep', '/'));
      if (!n) {
        var dots = el('span', 'cseg dots', '…');
        dots.title = chain.slice(0, -3).map(function (m) { return m.name; }).join(' / ');
        box.appendChild(dots);
        return;
      }
      var last = i === shown.length - 1;
      var label = n.name || xlate('root-label', '(root)');
      if (n.id === 0) {
        // The scan root's name is its full path; the crumb needs the leaf.
        var parts = String(n.path || n.name || '').split(/[\\/]/).filter(Boolean);
        if (parts.length) label = parts[parts.length - 1];
      }
      var b = el('button', 'cseg' + (last ? ' last' : ''), label);
      b.type = 'button';
      b.title = xlatef(last ? 'tm-crumb-title-root' : 'tm-crumb-title-zoom', [n.path || pathOfNode(n)],
        (n.path || pathOfNode(n)) + (last ? ' — treemap root' : ' — zoom the treemap to this folder'));
      if (last) b.setAttribute('aria-current', 'location');
      b.addEventListener('click', function () {
        if (n.id === rootId) return;
        drillTreemap(n.id, null);
      });
      box.appendChild(b);
    });
    box.title = xlatef('tm-crumb-title-root', [node.path || pathOfNode(node)],
      (node.path || pathOfNode(node)) + ' — treemap root');
  }

  // --------------------------------------------------------------- inspector
  function renderInspector() {
    var n = S.rowSel || S.focus;
    var kind = $('insp-kind'), path = $('insp-path');
    if (!kind || !path) return;
    if (!n) {
      kind.textContent = xlate('insp-no-selection', 'No selection');
      path.textContent = '—';
      ['insp-size', 'insp-alloc', 'insp-share', 'insp-files', 'insp-dirs', 'insp-mtime'].forEach(function (id) {
        $(id).textContent = '—';
      });
      $('insp-flags').textContent = '';
      $('insp-open').disabled = true;
      $('insp-up').disabled = true;
      return;
    }

    var full = n.path || pathOfNode(n);
    kind.textContent = n.is_dir ? (n.id === 0 ? xlate('insp-kind-root', 'Scan root') : xlate('folder', 'Folder')) : xlate('file', 'File');
    path.textContent = full || '—';
    path.title = full || '';
    $('insp-size').textContent = fmtBytes(n.size);
    $('insp-alloc').textContent = fmtBytes(n.alloc);
    // The root is always 100% of the scan even before a child page fills
    // rootSize; files fall back to the scan result when the /children parent
    // payload did not carry them. Both values also carry a full tooltip.
    var rootTotal = S.rootSize || (S.scan && S.scan.result && S.scan.result.size) || 0;
    var share = n.id === 0 ? 100 : (rootTotal ? (n.size / rootTotal) * 100 : 0);
    var files = n.files;
    if (n.is_dir && (files === undefined || files === null) && n.id === 0 && S.scan) {
      if (S.scan.result && S.scan.result.files !== undefined) files = S.scan.result.files;
      else if (S.scan.files !== undefined) files = S.scan.files;
    }
    $('insp-share').textContent = fmtPct(share);
    $('insp-share').title = rootTotal
      ? xlatef('tip-insp-share-bytes', [fmtInt(n.size), fmtInt(rootTotal)], '{0} of {1} bytes in this scan')
      : xlate('tip-insp-share-total', 'Share of the scan total');
    $('insp-files').textContent = n.is_dir ? fmtInt(files === undefined || files === null ? 0 : files) : '—';
    $('insp-files').title = n.is_dir
      ? xlatef('tip-insp-files', [fmtInt(files || 0)], '{0} files in this folder tree') : '';
    $('insp-dirs').textContent = n.is_dir ? fmtInt(n.dirs === undefined || n.dirs === null ? 0 : n.dirs) : '—';
    $('insp-mtime').textContent = fmtDate(n.mtime);
    $('insp-mtime').title = n.mtime ? fmtDateFull(n.mtime) : '';
    $('insp-newest-row').hidden = !(n.is_dir && n.newest);
    $('insp-newest').textContent = n.newest ? fmtDate(n.newest) : '—';
    $('insp-newest').title = n.newest ? fmtDateFull(n.newest) + ' — ' + xlate('tip-newest', 'Date of the most recently changed file in this folder and everything below it') : '';

    var fl = n.flags || 0;
    var flags = flagNames(n);
    var fb = $('insp-flags');
    fb.textContent = '';
    if (!flags.length) {
      fb.appendChild(el('span', 'flag neg', xlate('insp-no-attrs', 'no attributes')));
    } else {
      flags.forEach(function (f) { fb.appendChild(el('span', 'flag', f)); });
    }
    // Expert: the raw word next to the names, so the two can be compared.
    if (S.complexity === 'expert') {
      fb.appendChild(el('span', 'flag neg', flagsHex(fl)));
    }
    // A folder whose entries could not be read must say so here too: "0 B"
    // and "0 files" are not the whole truth.
    if ((n.errors || 0) > 0) {
      var errFlag = el('span', 'flag err-flag', nodeErrText(n.errors));
      errFlag.title = nodeErrText(n.errors);
      fb.appendChild(errFlag);
    }

    var parentId = S.parentOf[n.id];
    var canParent = parentId !== undefined && !!S.byId[parentId];
    $('insp-up').disabled = !canParent;
    $('insp-open').disabled = !(n.is_dir && S.focus && n.id !== S.focus.id);
  }

  function updateStatus() {
    var sel = S.rowSel || S.focus;
    var box = $('status-sel');
    if (!box) return;
    if (!sel) { box.textContent = xlate('status-nothing-selected', 'Nothing selected'); return; }
    var name = sel.name || '';
    var size = fmtBytes(sel.size);
    var bits = [name + ' · ' + size];
    box.title = (sel.path || pathOfNode(sel)) + ' · ' + size;
    if (S.price > 0) {
      // The selected row's share of the estimate, so "what would this cost to
      // keep" is answerable without leaving the table.
      var alloc = sel.alloc !== undefined && sel.alloc !== null ? sel.alloc : sel.size;
      bits.push(xlatef('insp-est', [fmtMoney(costOf(alloc))], 'est. {0}'));
      box.title += xlatef('insp-title-cost', [(sel.path || pathOfNode(sel)), fmtInt(alloc), fmtMoney(costOf(alloc)), fmtMoney(S.price)],
        ' · allocated ' + fmtInt(alloc) + ' bytes → est. ' + fmtMoney(costOf(alloc)) +
        ' at ' + fmtMoney(S.price) + '/GB (estimate, not a bill)');
    }
    box.textContent = bits.join(' · ');
    updateDiag();
  }

  // ---------------------------------------------------------- rich tooltips
  // A row is 28 px tall and a tile can be 46 px wide; neither fits a path, an
  // allocated size and an attribute list. One fixed-position tooltip carries
  // them for the tree, the contents table and the treemap, follows the pointer
  // or the keyboard focus, and is clamped to the viewport so it can never hang
  // off an edge. Escape closes it; it never takes the pointer, so sliding
  // along a row cannot make it flicker.
  var TIP_GAP = 10;

  function tipSpecForNode(n, path) {
    return {
      key: 'n' + n.id + ':' + (n.flags || 0) + ':' + (n.size || 0) + ':' +
        (n.alloc === undefined || n.alloc === null ? '' : n.alloc) + ':' + (path || ''),
      name: n.name || xlate('root-label', '(root)'),
      kind: n.is_dir ? (n.id === 0 ? xlate('kind-scan-root', 'scan root') : xlate('folder', 'folder')) : xlate('file', 'file'),
      path: path || '',
      size: n.size,
      alloc: n.alloc,
      pct: n._pct,
      files: n.is_dir ? n.files : null,
      dirs: n.is_dir ? n.dirs : null,
      mtime: n.mtime,
      flags: n.flags === undefined ? null : (n.flags || 0),
      note: n.is_dir ? xlate('tip-note-folder', 'Click selects · double-click opens · right-click for more') : ''
    };
  }

  function tipSpecForOther(rec) {
    return {
      key: 'o' + rec.count + ':' + Math.round(rec.value) + ':' + (rec.path || ''),
      name: tmOtherLabel(rec),
      kind: xlate('kind-grouped', 'grouped'),
      path: rec.path || '',
      size: rec.value,
      alloc: null,
      files: null,
      dirs: null,
      mtime: null,
      flags: null,
      note: xlatef('tip-note-other', [TM_MIN_W, TM_MIN_H],
        'Each is under {0}×{1} px. Double-click a folder to zoom in closer.')
    };
  }

  function tipRow(grid, k, v, title) {
    if (v === undefined || v === null || v === '') return;
    grid.appendChild(el('dt', '', k));
    var dd = el('dd', '', v);
    if (title) dd.title = title;
    grid.appendChild(dd);
  }

  function showRichTip(spec, rect) {
    var tip = $('rich-tip');
    if (!tip || !spec || !rect) return;
    if (tip._key !== spec.key) {
      tip._key = spec.key;
      tip.textContent = '';
      var head = el('div', 'rt-name');
      head.appendChild(document.createTextNode(spec.name));
      if (spec.kind) head.appendChild(el('span', 'rt-kind', spec.kind));
      tip.appendChild(head);
      if (spec.path) {
        var p = el('div', 'rt-path', spec.path);
        p.title = spec.path;
        tip.appendChild(p);
      }
      var grid = el('dl', 'rt-grid');
      tipRow(grid, xlate('th-size', 'Size'), fmtBytes(spec.size),
        spec.size === undefined || spec.size === null ? '' : xlatef('tip-bytes', [fmtInt(spec.size)], '{0} bytes'));
      tipRow(grid, xlate('insp-alloc', 'Allocated'),
        spec.alloc === undefined || spec.alloc === null ? '—' : fmtBytes(spec.alloc),
        spec.alloc === undefined || spec.alloc === null ? xlate('tip-alloc-unknown', 'Allocated size unknown')
          : xlatef('tip-bytes-disk', [fmtInt(spec.alloc)], '{0} bytes on disk'));
      tipRow(grid, xlate('col-pct', '% of parent'), fmtPct(spec.pct),
        spec.pct === undefined || spec.pct === null
          ? xlate('tip-pct-unknown', 'Share of the containing folder is unknown here')
          : xlate('tip-pct-folder-long', 'Share of the containing folder'));
      if (spec.files !== null) tipRow(grid, xlate('k-files', 'Files'), fmtInt(spec.files),
        xlate('tip-files-tree', 'Files in this folder tree'));
      if (spec.dirs !== null) tipRow(grid, xlate('pane-folders', 'Folders'), fmtInt(spec.dirs),
        xlate('tip-folders-tree', 'Folders in this folder tree'));
      if (spec.flags !== null) {
        var names = flagNames({ flags: spec.flags });
        tipRow(grid, xlate('tip-attributes', 'Attributes'), names.length ? names.join(' · ') : xlate('tip-none', 'none'),
          spec.flags ? flagsHex(spec.flags) + ' · ' + names.join(', ') : xlate('tip-no-flags-set', 'No attribute flags set'));
      }
      tipRow(grid, xlate('insp-modified', 'Modified'), fmtDate(spec.mtime),
        spec.mtime ? fmtDateFull(spec.mtime) : xlate('tip-modified-unknown', 'Modified time unknown'));
      if (grid.childNodes.length) tip.appendChild(grid);
      if (spec.note && S.complexity !== 'simple') tip.appendChild(el('div', 'rt-note', spec.note));
    }
    tip.hidden = false;
    placeRichTip(rect);
  }

  function placeRichTip(rect) {
    var tip = $('rich-tip');
    if (!tip || tip.hidden) return;
    var vw = window.innerWidth || document.documentElement.clientWidth || 0;
    var vh = window.innerHeight || document.documentElement.clientHeight || 0;
    var w = tip.offsetWidth, h = tip.offsetHeight;
    var x = rect.left + TIP_GAP;
    var y = (rect.bottom !== undefined ? rect.bottom : rect.top) + TIP_GAP;
    // Flip above the anchor when there is no room below; then clamp both axes
    // so the box always sits inside the viewport with an 8 px margin.
    if (y + h > vh - 8) {
      var above = rect.top - h - TIP_GAP;
      y = above >= 8 ? above : Math.max(8, vh - 8 - h);
    }
    if (x + w > vw - 8) x = vw - 8 - w;
    if (x < 8) x = 8;
    if (y < 8) y = 8;
    layout(tip).left = Math.round(x) + 'px';
    layout(tip).top = Math.round(y) + 'px';
  }

  function hideRichTip() {
    var tip = $('rich-tip');
    if (!tip || tip.hidden) return;
    tip.hidden = true;
    tip._key = '';
    tip.textContent = '';
  }

  function richTipVisible() {
    var tip = $('rich-tip');
    return !!(tip && !tip.hidden);
  }

  // ---------------------------------------------------------- context menu
  // Right-click, Shift+F10 or the menu key on anything that stands for a file
  // or folder. Every action shows or copies; none of them changes the disk.
  var ctxMenu = null;            // { el, back }
  function ctxOpen() { return !!ctxMenu; }

  function closeCtx(refocus) {
    if (!ctxMenu) return;
    var c = ctxMenu;
    ctxMenu = null;
    c.el.remove();
    if (refocus && c.back && c.back.focus) {
      try { c.back.focus({ preventScroll: true }); } catch (e) { c.back.focus(); }
    }
  }

  function revealInExplorer(path) {
    apiFetch(API + '/scans/' + encodeURIComponent(S.scanId) + '/reveal', { method: 'POST', body: { path: path } })
      .catch(function (e) {
        toast(e.status === 410 ? xlate('ctx-gone', 'It no longer exists. Scan again to see the current state.')
          : xlatef('ctx-reveal-failed', [e.detail || e.message], 'Could not show it in Explorer: {0}'), 'bad');
      });
  }

  // `node` is null for a row that only knows its path (top files, duplicates).
  function openCtx(node, path, x, y) {
    var back = document.activeElement;
    closeCtx(false);
    hideRichTip();
    if (!path) return;
    var name = (node && node.name) || path.slice(Math.max(path.lastIndexOf('\\'), path.lastIndexOf('/')) + 1) || path;
    var items = [];
    if (node && node.is_dir && (!S.focus || node.id !== S.focus.id || S.mode !== 'children')) {
      items.push([xlate('ctx-open', 'Open folder'), function () { focusNode(node, { expand: true, reveal: true }); }]);
    }
    if (S.meta && S.meta.reveal) {
      items.push([xlate('ctx-reveal', 'Show in Explorer'), function () { revealInExplorer(path); }]);
    }
    items.push([xlate('insp-copy-path', 'Copy path'), function () {
      copyText(path, xlate('copy-path-done', 'Copied path to clipboard'));
    }]);
    if (node && node.is_dir && node.id !== 0) {
      items.push([xlate('ctx-rescan', 'Scan this folder'), function () {
        $('scan-path').value = path;
        startScan();
      }]);
    }

    var m = el('div', 'ctx');
    m.setAttribute('role', 'menu');
    m.setAttribute('aria-label', xlatef('ctx-aria', [name], 'Actions for {0}'));
    var head = el('div', 'ctx-name', name);
    head.setAttribute('aria-hidden', 'true');
    head.title = path;
    m.appendChild(head);
    items.forEach(function (it) {
      var b = el('button', 'ctx-item', it[0]);
      b.type = 'button';
      b.setAttribute('role', 'menuitem');
      b.tabIndex = -1;
      b.addEventListener('click', function () { closeCtx(true); it[1](); });
      b.addEventListener('pointerenter', function () { b.focus({ preventScroll: true }); });
      m.appendChild(b);
    });
    document.body.appendChild(m);
    ctxMenu = { el: m, back: back };
    var w = m.offsetWidth, h = m.offsetHeight;
    layout(m).left = Math.round(clamp(x, 8, Math.max(8, window.innerWidth - w - 8))) + 'px';
    layout(m).top = Math.round(y + h > window.innerHeight - 8 ? Math.max(8, y - h) : y) + 'px';
    var all = m.querySelectorAll('.ctx-item');
    all[0].focus({ preventScroll: true });
    m.addEventListener('keydown', function (ev) {
      var i = Array.prototype.indexOf.call(all, document.activeElement), n = all.length;
      if (ev.key === 'ArrowDown') i = (i + 1) % n;
      else if (ev.key === 'ArrowUp') i = (i + n - 1) % n;
      else if (ev.key === 'Home') i = 0;
      else if (ev.key === 'End') i = n - 1;
      else if (ev.key === 'Escape' || ev.key === 'Tab') { ev.preventDefault(); ev.stopPropagation(); closeCtx(true); return; }
      else return;
      ev.preventDefault();
      ev.stopPropagation();
      all[i].focus({ preventScroll: true });
    });
    m.addEventListener('contextmenu', function (ev) { ev.preventDefault(); ev.stopPropagation(); });
    m.addEventListener('focusout', function (ev) { if (!m.contains(ev.relatedTarget)) closeCtx(false); });
  }

  function onContextMenu(ev) {
    var t = ev.target;
    // Typing and copying keep the menu of the browser.
    if (t.closest('input, textarea, select') || String(window.getSelection ? window.getSelection() : '')) return;
    var at = { x: ev.clientX, y: ev.clientY };
    function under(node) {       // the keyboard names no point: use the row itself
      var r = rowElRect(node);
      if (r) at = { x: r.left + 24, y: r.bottom };
    }
    var hit = null, row;
    if (!S.live && S.ready) {
      if ((row = t.closest('.dt-row'))) {
        var item = tableList.items[parseInt(row.dataset.idx, 10)];
        if (item) { selectRow(item, { focusGrid: true }); hit = [item, rowPathOf(item)]; }
      } else if ((row = t.closest('.trow'))) {
        var n = S.byId[parseInt(row.dataset.id, 10)];
        if (n) { try { $('tree-grid').focus({ preventScroll: true }); } catch (e) { /* focus is a courtesy */ } hit = [n, pathOfNode(n)]; }
      } else if ((row = t.closest('[data-path]')) && t.closest('#top-body, #dup-body')) {
        hit = [null, row.dataset.path];
      } else if (t.closest('#tm-wrap')) {
        var cv = $('treemap'), box = cv.getBoundingClientRect(), keyed = lastInput === 'keyboard';
        var rec = keyed ? S.tmTop[S.tmPick] : tmHit(ev.clientX - box.left, ev.clientY - box.top);
        if (keyed && rec) at = { x: box.left + rec.x + 12, y: box.top + rec.y + rec.h };
        if (rec && !rec.other) hit = [S.byId[rec.node.id] || rec.node, rec.path];
        else if (!rec && S.tm && tmHubHit(ev)) hit = [S.byId[S.tmRoot] || S.tm, S.tm.path];
      } else if (t.closest('#ct-grid') && S.rowSel) {
        under($('ctr-' + S.rowSelId));
        hit = [S.rowSel, rowPathOf(S.rowSel)];
      } else if (t.closest('#tree-grid') && S.byId[S.treeSel]) {
        under($('tr-' + S.treeSel));
        hit = [S.byId[S.treeSel], pathOfNode(S.byId[S.treeSel])];
      }
    }
    if (hit && hit[1]) {
      ev.preventDefault();
      openCtx(hit[0], hit[1], at.x, at.y);
    } else {
      closeCtx(false);
      // "Back" and "Save as" belong to a browser, not to an app window.
      if (S.meta && S.meta.app) ev.preventDefault();
    }
  }

  function wireCtx() {
    document.addEventListener('contextmenu', onContextMenu);
    // Asked for by key as well, so it does not depend on the browser turning
    // the key into an event of its own.
    document.addEventListener('keydown', function (ev) {
      if (ev.key !== 'ContextMenu' && !(ev.key === 'F10' && ev.shiftKey)) return;
      if (!ev.target.closest || !ev.target.closest('#ct-grid, #tree-grid, #tm-wrap')) return;
      lastInput = 'keyboard';
      onContextMenu({ target: ev.target, clientX: 0, clientY: 0, preventDefault: function () { ev.preventDefault(); } });
    });
    document.addEventListener('pointerdown', function (ev) { if (ctxMenu && !ctxMenu.el.contains(ev.target)) closeCtx(false); }, true);
    document.addEventListener('scroll', function () { closeCtx(false); }, true);
    window.addEventListener('resize', function () { closeCtx(false); });
    window.addEventListener('blur', function () { closeCtx(false); });
  }

  function rowElRect(node) {
    if (!node || !node.getBoundingClientRect) return null;
    return node.getBoundingClientRect();
  }

  // Hover: delegated, so recycled virtual rows need no per-row wiring.
  function hoverRichTip(ev, kind) {
    if (S.live || ctxOpen()) return;
    var row = ev.target && ev.target.closest ? ev.target.closest(kind === 'table' ? '.dt-row' : '.trow') : null;
    if (!row) { hideRichTip(); return; }
    var rect = rowElRect(row);
    if (kind === 'table') {
      var idx = parseInt(row.dataset.idx, 10);
      var item = tableList && tableList.items[idx];
      if (!item) { hideRichTip(); return; }
      showRichTip(tipSpecForNode(item, rowPathOf(item)), rect);
    } else {
      var n = S.byId[parseInt(row.dataset.id, 10)];
      if (!n) { hideRichTip(); return; }
      showRichTip(tipSpecForNode(n, pathOfNode(n)), rect);
    }
  }

  // Keyboard: the grid keeps focus (roving aria-activedescendant), so "the
  // focused row" is the selected one. Pointer-driven focus stays quiet: a
  // click that lands on a row already shows the hover tip.
  var lastInput = 'keyboard';

  function focusRichTip() {
    if (lastInput !== 'keyboard') return;
    var ae = document.activeElement;
    var grid = $('ct-grid'), tree = $('tree-grid'), cv = $('treemap');
    if (ae === grid && S.rowSel) {
      var el2 = $('ctr-' + S.rowSelId) || grid;
      showRichTip(tipSpecForNode(S.rowSel, rowPathOf(S.rowSel)), rowElRect(el2));
    } else if (ae === tree && S.treeSel >= 0 && S.byId[S.treeSel]) {
      var node = $('tr-' + S.treeSel) || tree;
      showRichTip(tipSpecForNode(S.byId[S.treeSel], pathOfNode(S.byId[S.treeSel])), rowElRect(node));
    } else if (ae === cv) {
      var rec = S.tmHover || S.tmTop[S.tmPick];
      if (!rec) return;
      showRichTip(rec.other ? tipSpecForOther(rec) : tipSpecForNode(rec.node, rec.path), tmRecRect(rec));
    }
  }

  function tmRecRect(rec) {
    var cv = $('treemap');
    if (!cv || !rec) return null;
    var r = cv.getBoundingClientRect();
    return {
      left: r.left + rec.x, top: r.top + rec.y,
      right: r.left + rec.x + rec.w, bottom: r.top + rec.y + rec.h
    };
  }

  // ---------------------------------------------------------------- table DOM
  // Human explanations for the header tooltips: every truncated label gets a
  // full sentence on hover, and the number columns say what they count.
  var COL_TITLES = {
    name: 'Name — click to sort',
    size: 'Logical size of the file or subtree',
    pct: 'Share of the current folder',
    alloc: 'Allocated size on disk (clusters actually used)',
    cost: 'Estimate: allocated bytes × price per GB (10⁹ bytes). Not a bill',
    files: 'Files in this subtree',
    dirs: 'Folders in this subtree',
    mtime: 'Last write time',
    owner: 'Owner, when the scan recorded one',
    attrs: 'Special attributes: compressed, sparse, hidden',
    flags: 'Raw attribute flag word, exactly as the API sent it'
  };
  function colTitle(key) {
    var k = 'col-title-' + key;
    return xlate(k, COL_TITLES[key] || key);
  }

  function buildTableHead() {
    var head = $('ct-head');
    if (!head) return;
    head.textContent = '';
    var cols = visibleCols();
    cols.forEach(function (col) {
      var th = el('div', 'th ' + col.cls + (col.num ? ' num' : ''));
      th.setAttribute('role', 'columnheader');
      th.dataset.col = col.key;
      if (col.key === 'name') th.classList.add('pinned');
      if (col.sort) th.classList.add('sortable');
      var deltaCol = col.key === 'size' && S.delta.on;
      th.appendChild(el('span', 'lbl', deltaCol ? xlate('delta-btn', '\u0394 Size') : xlate(COL_I18N[col.key] || col.key, col.label)));
      th.title = (deltaCol ? xlate('col-title-size-delta', 'Size change since the previous scan of this folder — click to sort by it')
        : colTitle(col.key)) + ' · ' + xlate('tip-col-drag', 'Drag to resize · double-click to reset');
      var sort = el('span', 'sort');
      sort.setAttribute('aria-hidden', 'true');
      th.appendChild(sort);
      if (col.sort) {
        th.tabIndex = 0;
        th.setAttribute('aria-sort', 'none');
      }
      var grip = el('span', 'grip');
      grip.dataset.grip = col.key;
      grip.title = xlate('tip-col-drag', 'Drag to resize · double-click to reset');
      th.appendChild(grip);
      head.appendChild(th);
    });
    $('ct-grid').setAttribute('aria-colcount', String(cols.length));
    $('ct-grid').setAttribute('aria-rowcount', String((tableList ? tableList.items.length : 0) + 1));
    applyCols();
    updateSortHeaders();
    if (tableList) tableList.reset();
  }

  function colWidth(col) {
    var w = S.colW[col.key];
    if (w === undefined) w = S.colFit[col.key];
    if (w === undefined) w = col.width;
    return Math.max(col.min || 40, w || 0);
  }

  function applyCols() {
    var scroll = $('ct-scroll');
    var avail = Math.max(96, (scroll ? scroll.clientWidth : 800) - 1);
    NAME_MIN = clamp(avail - 100, 48, 150);
    fitCols(avail);
    var cols = visibleCols();
    var sig = cols.map(function (c) { return c.key; }).join(',');
    if (sig !== S.colSig) {
      S.colSig = sig;
      buildTableHead();
      syncColNote();
      return;
    }
    var others = 0;
    cols.forEach(function (c) { if (c.key !== 'name') others += colWidth(c); });
    // The Name column keeps its persisted width when the user has set one;
    // otherwise it takes the leftover space, with a floor so a narrow pane
    // overflows (and scrolls) instead of squeezing the data columns away.
    var nameW = S.colW.name !== undefined ? Math.max(NAME_MIN, S.colW.name) : Math.max(NAME_MIN, avail - others);
    var total = nameW + others;
    if (total < avail) { nameW += (avail - total); total = avail; }

    if (S.colW.name === undefined && nameW > 560) { nameW = 560; total = nameW + others; }
    var parts = cols.map(function (c) {
      if (c.key === 'name') return Math.round(nameW) + 'px';
      return Math.round(colWidth(c)) + 'px';
    });
    var root = $('ct-grid');
    layout(root).setProperty('--cols', parts.join(' '));
    layout(root).setProperty('--tw', Math.round(total) + 'px');
    // Tell CSS (and anyone reading the DOM) that the table is wider than its
    // viewport: the Name column should pin and the pane scrolls sideways.
    root.classList.toggle('is-narrow', total > avail + 1);
    syncHeadScroll();
  }

  // Says which columns had to go; the reader can then make room for them.
  function syncColNote() {
    var foot = $('ct-foot'), note = $('ct-cols-note');
    var gone = Object.keys(S.colDrop);
    if (note) note.remove();
    if (!foot || !gone.length || !S.ready) return;
    note = el('span', 'cols-note', xlatef('ct-cols-hidden', [gone.length], '{0} columns do not fit'));
    note.id = 'ct-cols-note';
    note.title = xlatef('ct-cols-hidden-title', [COLS.filter(function (c) { return S.colDrop[c.key]; }).map(function (c) {
      return xlate(COL_I18N[c.key] || c.key, c.label);
    }).join(', ')], 'No room for: {0}. Make this pane wider or hide the map to see more columns.');
    foot.appendChild(note);
  }

  function syncHeadScroll() {
    var sc = $('ct-scroll'), wrap = $('ct-headwrap'), head = $('ct-head');
    if (!sc || !wrap) return;
    // Keep the header's scrollport exactly as wide as the body's. Without
    // this the header spans the vertical scrollbar, its scrollLeft clamps
    // ~10 px early and the last headers drift out of line at full pan.
    if (sc.clientWidth > 0 && wrap.clientWidth !== sc.clientWidth) {
      layout(wrap).width = sc.clientWidth + 'px';
    }
    // Scroll the header strip itself instead of translating it: a pinned
    // (position: sticky) Name header then stays put while the other headers
    // slide underneath, and the two strips stay pixel-locked.
    if (head) layout(head).transform = '';
    wrap.scrollLeft = sc.scrollLeft;
  }

  // ======================================================= file-type groups
  // Seven buckets are the analyser's vocabulary and the mapping is editable:
  // every extension belongs to exactly one bucket, the table is persisted in
  // localStorage, and anything unlisted - plus every name with no suffix -
  // counts as Other.
  function groupLabel(g) {
    var k = 'group-' + (g && g.key ? g.key : 'other');
    return xlate(k, (g && g.label) || '');
  }
  var GROUP_DEFAULTS = [
    { key: 'images', label: 'Images', swatch: '#3f7fe8', exts: ['.jpg', '.jpeg', '.png', '.gif', '.bmp', '.webp', '.tif', '.tiff', '.svg', '.heic', '.heif', '.avif', '.ico', '.psd', '.raw', '.cr2', '.nef', '.arw', '.dng', '.jxl'] },
    { key: 'video', label: 'Video', swatch: '#a955c4', exts: ['.mp4', '.mkv', '.avi', '.mov', '.wmv', '.webm', '.m4v', '.mpg', '.mpeg', '.flv', '.m2ts', '.ts', '.3gp', '.vob', '.ogv'] },
    { key: 'audio', label: 'Audio', swatch: '#1f9184', exts: ['.mp3', '.wav', '.flac', '.aac', '.ogg', '.opus', '.wma', '.m4a', '.aiff', '.aif', '.mid', '.midi', '.ape', '.dsf'] },
    { key: 'documents', label: 'Documents', swatch: '#9a6b12', exts: ['.pdf', '.doc', '.docx', '.xls', '.xlsx', '.ppt', '.pptx', '.odt', '.ods', '.odp', '.rtf', '.txt', '.md', '.csv', '.epub', '.pages', '.numbers', '.key', '.one', '.vsd', '.vsdx'] },
    { key: 'archives', label: 'Archives', swatch: '#b85a33', exts: ['.zip', '.rar', '.7z', '.tar', '.gz', '.tgz', '.bz2', '.xz', '.zst', '.iso', '.cab', '.msi', '.jar', '.war', '.volundex', '.img', '.vhd', '.vhdx'] },
    { key: 'code', label: 'Code', swatch: '#6b7be0', exts: ['.js', '.mjs', '.cjs', '.ts', '.tsx', '.jsx', '.c', '.h', '.cc', '.cpp', '.cxx', '.hpp', '.hh', '.cs', '.java', '.py', '.rb', '.go', '.rs', '.php', '.swift', '.kt', '.kts', '.scala', '.lua', '.pl', '.sql', '.sh', '.bash', '.zsh', '.ps1', '.bat', '.cmd', '.html', '.htm', '.css', '.scss', '.sass', '.less', '.json', '.xml', '.yaml', '.yml', '.toml', '.ini', '.cfg', '.conf', '.gradle', '.cmake', '.mk', '.patch', '.diff'] },
    { key: 'other', label: 'Other', swatch: '#5f6b78', exts: [] }
  ];

  function normExt(v) {
    var s = String(v === undefined || v === null ? '' : v).trim().toLowerCase();
    if (!s) return '';
    if (s.charAt(0) !== '.') s = '.' + s;
    return s === '.' ? '' : s;
  }

  // The stored table is untrusted input: it is rebuilt over the seven known
  // buckets in a fixed order, so a hand-edited or older value cannot invent a
  // bucket or lose one.
  function loadGroupTable() {
    var raw = storeGet('volundex.groups.v1', '');
    var stored = null;
    if (raw) {
      try { var v = JSON.parse(raw); if (v && v.length) stored = v; } catch (e) { stored = null; }
    }
    var out = [];
    GROUP_DEFAULTS.forEach(function (d) {
      var src = null;
      if (stored) {
        for (var i = 0; i < stored.length; i++) {
          if (stored[i] && stored[i].key === d.key) { src = stored[i]; break; }
        }
      }
      var exts = [];
      if (src && src.exts && src.exts.length) {
        for (var k = 0; k < src.exts.length; k++) {
          var e = normExt(src.exts[k]);
          if (e && exts.indexOf(e) < 0) exts.push(e);
        }
      } else {
        exts = d.exts.slice();
      }
      out.push({ key: d.key, label: d.label, swatch: d.swatch, exts: exts });
    });
    S.groups = out;
    buildGroupIndex();
  }

  function saveGroupTable() {
    storeSet('volundex.groups.v1', JSON.stringify(S.groups.map(function (g) {
      return { key: g.key, exts: g.exts };
    })));
  }

  // Later groups win, so a duplicate extension resolves to the group listed
  // furthest down the table - the same rule the editor explains.
  function buildGroupIndex() {
    var idx = {};
    S.groups.forEach(function (g) {
      if (g.key === 'other') return;                 // Other is the catch-all
      for (var i = 0; i < g.exts.length; i++) idx[g.exts[i]] = g.key;
    });
    S.extGroup = idx;
  }

  function groupByKey(key) {
    for (var i = 0; i < S.groups.length; i++) if (S.groups[i].key === key) return S.groups[i];
    return null;
  }

  function groupOfExt(ext) { return S.extGroup[ext] || 'other'; }

  // Same suffix rule as the server's by_extension(): the last dot decides; a
  // leading dot, a trailing dot, a separator after the dot or a suffix longer
  // than 12 bytes all mean "no extension".
  function extOfName(name) {
    var s = String(name === undefined || name === null ? '' : name);
    var dot = s.lastIndexOf('.');
    if (dot <= 0 || dot + 1 >= s.length) return '';
    var e = s.slice(dot);
    if (e.indexOf('\\') >= 0 || e.indexOf('/') >= 0) return '';
    if (e.length > 12) return '';
    return e.toLowerCase();
  }

  // ------------------------------------------------------------------ cost
  // Storage is sold per decimal GB, so the estimate is price x allocated bytes
  // / 1e9. It is labelled "Est." everywhere because it ignores RAID overhead,
  // snapshots, dedupe, VAT and everything else a bill contains.
  function costOf(bytes) {
    if (!(S.price > 0)) return 0;
    return (bytes || 0) / 1e9 * S.price;
  }

  function fmtMoney(v) {
    var sym = S.currency || '$';
    if (!(v > 0)) return '—';
    var dec = ensureFmt().dec;
    if (v < 0.01) return '<' + sym + dec.format(0.01);
    if (v >= 1000) return sym + ensureFmt().int.format(Math.round(v));
    return sym + dec.format(v);
  }

  // --------------------------------------------------------------- filters
  function filterActive() {
    return !!(S.filters.group || S.filters.hideEmpty || S.filters.minSize > 0);
  }

  function describeFilters() {
    var bits = [];
    if (S.filters.group) {
      var g = groupByKey(S.filters.group);
      bits.push(xlatef('flt-desc-group', [g ? groupLabel(g) : S.filters.group], 'the {0} filter'));
    }
    if (S.filters.hideEmpty) bits.push(xlate('flt-desc-hideempty', 'hide empty folders'));
    if (S.filters.minSize > 0) bits.push(xlatef('flt-desc-minsize', [fmtBytes(S.filters.minSize)], 'the {0} minimum'));
    return bits.join(xlate('flt-join-and', ' and '));
  }

  // Applied to the row list before the virtual list sees it: the DOM stays
  // bounded, and #ct-grid's aria-rowcount describes the filtered count.
  function passesViewFilters(it) {
    if (S.filters.group) {
      if (it.is_dir) return false;                       // folders have no suffix
      if (groupOfExt(extOfName(it.name)) !== S.filters.group) return false;
    }
    if (S.filters.hideEmpty && it.is_dir && !((it.files || 0) > 0)) return false;
    if (S.filters.minSize > 0 && (it.size || 0) < S.filters.minSize) return false;
    return true;
  }

  function persistFilters() {
    storeSet('volundex.filters.v2', JSON.stringify(S.filters));
  }

  function updateFilterSummary() {
    var box = $('flt-summary');
    var btn = $('flt-clear');
    if (btn) btn.hidden = !filterActive();
    var sel = $('flt-group');
    if (sel && sel.value !== S.filters.group) sel.value = S.filters.group;
    if (!box) return;
    if (!filterActive()) { box.textContent = ''; box.title = ''; return; }
    var raw = S.view.rawCount || 0;
    var shown = S.view.items.length;
    var hidden = Math.max(0, raw - shown);
    var bits = [xlatef('flt-sum-rows', [fmtInt(shown), fmtInt(raw)], '{0} of {1} rows')];
    if (S.filters.group) {
      var g = groupByKey(S.filters.group);
      bits.push(xlatef('flt-sum-only', [g ? groupLabel(g) : S.filters.group], '{0} only'));
    }
    if (S.filters.hideEmpty) bits.push(xlate('flt-sum-empty', 'empties hidden'));
    if (S.filters.minSize > 0) bits.push('≥ ' + fmtBytes(S.filters.minSize));
    if (hidden > 0) bits.push(xlatef('flt-sum-hidden', [fmtInt(hidden)], '{0} hidden'));
    box.textContent = bits.join(' · ');
    box.title = xlatef('flt-sum-title', [box.textContent],
      bits.join(' · ') + ' — filters act on the rows on screen; the grid reports the filtered count.');
  }

  function fillGroupSelect() {
    var sel = $('flt-group');
    if (!sel) return;
    var cur = S.filters.group;
    sel.textContent = '';
    var opt = document.createElement('option');
    opt.value = '';
    opt.textContent = xlate('flt-all-types', 'all types');
    sel.appendChild(opt);
    S.groups.forEach(function (g) {
      var o = document.createElement('option');
      o.value = g.key;
      o.textContent = groupLabel(g);
      sel.appendChild(o);
    });
    sel.value = cur;
  }

  function setGroupFilter(key) {
    S.filters.group = (S.filters.group === key) ? '' : key;
    persistFilters();
    refreshTable();
    renderGroups();
  }

  function clearFilters() {
    S.filters = { group: '', hideEmpty: false, minSize: 0 };
    persistFilters();
    var cb = $('flt-hideempty');
    if (cb) cb.checked = false;
    var ms = $('flt-minsize');
    if (ms) {
      ms.value = '';
      setFieldError(ms, 'flt-minsize-err', '', ms.parentNode);
    }
    refreshTable();
    renderGroups();
  }

  // ======================================================= display options
  // Three independent, persisted display rules live here plus the expand-by-rule
  // commands for the tree. All of it paints or reshapes what is already
  // rendered: no rule adds or removes a row, so aria-rowcount stays honest and
  // the two virtual lists keep the DOM bounded.

  // ------------------------------------------------------- highlight rules
  //   bold — rows at or above a size threshold the user types
  //   blue — compressed or sparse files
  //   red  — a full path longer than 260 characters (MAX_PATH)
  // The API's flag word is authoritative for compression. Some responses carry
  // `alloc` and `size` but no NF_COMPRESSED/NF_SPARSE bit (the walker sets them
  // only when the file system reports the attribute), so a file whose
  // allocation is smaller than its logical size is treated as compressed too:
  // it demonstrably occupies fewer bytes on disk than it reads. The legend says
  // so, because that half of the rule is an inference rather than a flag.
  function isCompressedItem(it) {
    var f = it.flags || 0;
    if (f & (NF_COMPRESSED | NF_SPARSE)) return true;
    if (it.is_dir) return false;                 // a folder total is a sum, not a file
    var a = it.alloc, s = it.size;
    return a !== undefined && a !== null && s !== undefined && s !== null && a > 0 && a < s;
  }

  function rowPathOf(it) {
    if (!it) return '';
    return it._path || it.path || pathOfNode(it) || '';
  }

  function hlClassFor(it, path) {
    var out = '';
    if (S.hl.big && S.hl.threshold > 0 && (it.size || 0) >= S.hl.threshold) out += ' hl-big';
    if (S.hl.compress && isCompressedItem(it)) out += ' hl-compress';
    if (S.hl.longPath && path && path.length > LONG_PATH_MAX) out += ' hl-long';
    return out;
  }

  function loadHighlightPrefs() {
    var raw = storeGet(HL_KEY, '');
    if (!raw) return;
    var v = null;
    try { v = JSON.parse(raw); } catch (e) { v = null; }
    if (!v || typeof v !== 'object') return;
    if (typeof v.big === 'boolean') S.hl.big = v.big;
    if (typeof v.compress === 'boolean') S.hl.compress = v.compress;
    if (typeof v.longPath === 'boolean') S.hl.longPath = v.longPath;
    var n = parseInt(v.threshold, 10);
    if (n > 0 && n <= 1e15) S.hl.threshold = n;
    if (typeof v.text === 'string' && v.text) S.hl.text = v.text;
    else S.hl.text = fmtBytes(S.hl.threshold);
  }

  function saveHighlightPrefs() {
    storeSet(HL_KEY, JSON.stringify({
      big: S.hl.big, compress: S.hl.compress, longPath: S.hl.longPath,
      threshold: S.hl.threshold, text: S.hl.text
    }));
  }

  function hlOnCount() {
    return (S.hl.big ? 1 : 0) + (S.hl.compress ? 1 : 0) + (S.hl.longPath ? 1 : 0);
  }

  function syncHighlight(full) {
    var b = $('hl-big'), c = $('hl-compress'), l = $('hl-long');
    if (b) b.setAttribute('aria-pressed', S.hl.big ? 'true' : 'false');
    if (c) c.setAttribute('aria-pressed', S.hl.compress ? 'true' : 'false');
    if (l) l.setAttribute('aria-pressed', S.hl.longPath ? 'true' : 'false');
    var val = $('hl-thresh-val');
    if (val) val.textContent = S.hl.text || fmtBytes(S.hl.threshold);
    var inp = $('hl-threshold');
    if (inp && document.activeElement !== inp) inp.value = S.hl.text || '';
    if (inp) inp.disabled = !S.hl.big;
    var note = $('hl-note');
    if (note) {
      var n = hlOnCount();
      note.textContent = n ? xlatef('hl-note-on', [n]) : xlate('hl-note-off', 'all rules off — nothing is painted');
      note.title = xlatef('tip-hl-note', [S.hl.text || fmtBytes(S.hl.threshold),
        S.hl.compress ? xlate('word-on', 'on') : xlate('word-off', 'off'),
        S.hl.longPath ? xlate('word-on', 'on') : xlate('word-off', 'off'),
        LONG_PATH_MAX],
        'Bold: rows ≥ {0}. Compressed/sparse: {1} — the flag word, or allocated < logical for a file. Long path: {2} — over {3} characters. The legend is the switch, and the choice survives a reload.');
    }
    var btn = $('hl-btn');
    if (btn) {
      btn.setAttribute('aria-expanded', $('hl-bar') && !$('hl-bar').hidden ? 'true' : 'false');
      btn.title = xlatef('tip-hl-btn', [hlOnCount()], 'Highlight rules and their legend — {0} of 3 on');
    }
    if (full) {
      refreshTable();
      if (S.ready) rebuildTree();
    }
  }

  function setHighlightRule(key) {
    if (key !== 'big' && key !== 'compress' && key !== 'longPath') return;
    S.hl[key] = !S.hl[key];
    saveHighlightPrefs();
    syncHighlight(true);
  }

  function setHighlightThreshold(text) {
    var n = parseSize(text);
    if (!(n > 0)) {
      toast(xlate('toast-bad-threshold', 'Threshold must be a size such as 500M, 1G or 1.5T'), 'bad');
      syncHighlight(false);
      return;
    }
    S.hl.threshold = n;
    S.hl.text = String(text || '').trim() || fmtBytes(n);
    saveHighlightPrefs();
    syncHighlight(true);
  }

  // --------------------------------------------------------- column chooser
  // The choice is a set of hidden keys, so a column the API starts exposing
  // later (owner, cost) still defaults to visible and the grid's aria-colcount
  // follows visibleCols() on every rebuild.
  function loadColVis() {
    var raw = storeGet(COL_KEY, '');
    if (!raw) return;
    var v = null;
    try { v = JSON.parse(raw); } catch (e) { v = null; }
    if (!v || typeof v !== 'object') return;
    var out = {};
    COLS.forEach(function (c) {
      if (c.key !== 'name' && v[c.key] === false) out[c.key] = false;
    });
    S.colVis = out;
  }

  function saveColVis() { storeSet(COL_KEY, JSON.stringify(S.colVis)); }

  function buildColList() {
    var box = $('col-list');
    if (!box) return;
    box.textContent = '';
    COLS.forEach(function (col) {
      if (!colAtLevel(col)) return;
      var lab = el('label', 'chk tight');
      lab.title = colTitle(col.key) +
        (col.key === 'name' ? xlatef('col-always-shown', [''], '{0} — always shown') : '');
      var cb = document.createElement('input');
      cb.type = 'checkbox';
      cb.id = 'cv-' + col.key;
      cb.dataset.col = col.key;
      cb.checked = colChosen(col);
      cb.disabled = col.key === 'name';
      cb.addEventListener('change', function () { setColVisible(col.key, cb.checked); });
      lab.appendChild(cb);
      lab.appendChild(document.createTextNode(' ' + xlate(COL_I18N[col.key] || col.key, col.label)));
      box.appendChild(lab);
    });
    syncColList();
  }

  function syncColList() {
    var box = $('col-list');
    if (box) {
      var boxes = box.querySelectorAll('input[data-col]');
      for (var i = 0; i < boxes.length; i++) {
        var key = boxes[i].dataset.col;
        boxes[i].checked = colChosen({ key: key });
      }
    }
    var note = $('col-note');
    if (note) {
      var shown = visibleCols().length;
      var possible = COLS.filter(function (c) { return colAtLevel(c) && colReady(c); }).length;
      note.textContent = xlatef('col-note-count', [shown, possible], '{0} of {1} shown');
      note.title = xlatef('col-note-title', [shown],
        'The grid reports aria-colcount=' + shown +
        '. Name is always shown; a column the API has no data for (Owner, ' +
        'Est. cost) is only offered once that data exists.');
    }
    var btn = $('col-btn');
    if (btn) btn.title = xlatef('tip-col-btn', [visibleCols().length], 'Show or hide table columns — {0} shown');
  }

  function setColVisible(key, on) {
    if (!key || key === 'name') return;
    if (on) delete S.colVis[key];
    else S.colVis[key] = false;
    saveColVis();
    // A sort arrow on a hidden column cannot be seen, so a hidden sort key
    // falls back to the column the table already leans on.
    if (!on && S.sort.key === key) S.sort = { key: 'size', order: 'desc' };
    buildTableHead();
    refreshTable();
    syncColList();
  }

  function showAllCols() {
    S.colVis = {};
    saveColVis();
    buildTableHead();
    refreshTable();
    syncColList();
  }

  // One bar at a time: the two inline panels are both under the toolbar, and
  // opening the second while the first is open would push the table down twice.
  function setViewBar(id, open) {
    ['hl-bar', 'col-bar'].forEach(function (other) {
      var box = $(other);
      if (!box) return;
      var on = other === id ? !!open : false;
      box.hidden = !on;
      var btn = $(other === 'hl-bar' ? 'hl-btn' : 'col-btn');
      if (btn) btn.setAttribute('aria-expanded', on ? 'true' : 'false');
      if (on) {
        var first = box.querySelector('input:not([disabled]), button');
        if (first) first.focus();
      }
    });
    if (id === 'col-bar' && open) syncColList();
  }

  // ------------------------------------------------------------ Δ Size view
  // "Show size changes instead of absolute values". The reference is the most
  // recent *previous finished scan of the same folder still held in memory*:
  // its /tree gives a path→size map (bounded to 40 000 nodes and 12 levels by
  // the API), and the Size column subtracts it.
  //
  // /scans/{id}/history is consulted as well. It stores one record per CLI
  // scan of a root, so when no second scan is in memory it can still prove a
  // previous scan exists and give the folder total — but it holds no per-path
  // values. That case is labelled instead of guessed: rows show — and the note
  // reports the folder-level change.
  function scanKey(p) {
    return String(p || '').replace(/[\\/]+$/, '').replace(/\//g, '\\').toLowerCase();
  }

  function findPrevScan() {
    var cur = S.scan || {};
    var key = scanKey(cur.path);
    if (!key) return null;
    var best = null;
    (S.recent || []).forEach(function (s) {
      if (!s || s.id === S.scanId || s.state !== 'done') return;
      if (scanKey(s.path) !== key) return;
      if (cur.started_unix && s.started_unix && s.started_unix > cur.started_unix) return;
      if (!best || (s.started_unix || 0) > (best.started_unix || 0)) best = s;
    });
    return best;
  }

  function deltaOf(it) {
    var d = S.delta;
    if (!S.delta.on || !d.ready || d.kind !== 'scan' || !d.map) return null;
    var p = scanKey(rowPathOf(it));
    if (!p) return null;
    if (Object.prototype.hasOwnProperty.call(d.map, p)) return (it.size || 0) - d.map[p];
    // Absent from the reference tree is not proof of "new": /tree caps each
    // folder at 64 children, so a row can simply be outside the sample.
    return null;
  }

  function fmtDelta(v) {
    if (v === null || v === undefined) return '—';
    if (v === 0) return '0 B';
    return (v > 0 ? '+' : '\u2212') + fmtBytes(Math.abs(v));
  }

  function paintSizeCell(td, item) {
    if (!td) return;
    td.classList.remove('d-up', 'd-down', 'd-flat', 'd-unknown');
    if (!S.delta.on) {
      setTxt(td, item.size === undefined ? '—' : fmtBytes(item.size));
      td.title = item.size === undefined
        ? xlate('tip-size-unknown', 'Size unknown')
        : xlatef('tip-size-bytes', [fmtInt(item.size)], '{0} bytes');
      return;
    }
    if (!S.delta.ready || S.delta.kind === 'loading') {
      setTxt(td, '…');
      td.classList.add('d-unknown');
      td.title = xlate('tip-delta-reading', 'Reading the previous scan…');
      return;
    }
    if (S.delta.kind === 'none') {
      setTxt(td, '—');
      td.classList.add('d-unknown');
      td.title = xlate('toast-no-prev-scan', 'No previous scan of this folder to compare against');
      return;
    }
    var dv = deltaOf(item);
    if (dv === null) {
      setTxt(td, '—');
      td.classList.add('d-unknown');
      td.title = S.delta.kind === 'history'
        ? xlate('delta-title-history-unknown', 'History stores the folder total per scan, not per-folder sizes — no row value to compare')
        : xlate('delta-title-sample', 'Not in the compared sample of the previous scan (64 children per folder, 40 000 nodes)');
      return;
    }
    setTxt(td, fmtDelta(dv));
    td.classList.add(dv > 0 ? 'd-up' : dv < 0 ? 'd-down' : 'd-flat');
    var was = (item.size || 0) - dv;
    td.title = (dv > 0 ? xlate('delta-grew', 'Grew by ') : dv < 0 ? xlate('delta-shrank', 'Shrank by ')
        : xlate('delta-unchanged', 'Unchanged — ')) +
      (dv === 0 ? '' : fmtBytes(Math.abs(dv)) + ': ') +
      fmtBytes(was) + ' → ' + fmtBytes(item.size || 0) +
      (S.delta.label ? xlatef('delta-since', [S.delta.label], ' since {0}') : '');
  }

  function deltaSourceLabel() {
    var d = S.delta;
    if (!d.ready) return '';
    if (d.kind === 'scan') return xlatef('delta-src-scan', [d.label], 'scan of {0}');
    if (d.kind === 'history') return xlatef('delta-src-history', [d.label], 'history point {0}');
    return '';
  }

  function syncDelta() {
    var btn = $('delta-btn');
    if (btn) {
      btn.setAttribute('aria-pressed', S.delta.on ? 'true' : 'false');
      btn.title = S.delta.on
        ? xlate('delta-btn-on', 'Showing size changes — click for absolute sizes')
        : xlate('delta-btn-off', 'Show size changes since the previous scan of this folder instead of absolute sizes');
    }
    var note = $('delta-note');
    if (!note) return;
    note.dataset.state = '';
    if (!S.delta.on) { note.textContent = ''; note.title = ''; return; }
    if (!S.ready) {
      note.textContent = xlate('delta-waiting', 'Δ waiting for a scan');
      note.title = xlate('tip-delta-needs-scan', 'The size-change view needs a finished scan before it can look for an earlier one');
      return;
    }
    if (S.delta.busy || S.delta.kind === 'loading') {
      note.textContent = xlate('delta-reading', 'Δ reading the previous scan…');
      note.title = xlate('tip-delta-asking', 'Asking /history and the scan list for a reference point');
      return;
    }
    if (S.delta.kind === 'scan') {
      note.textContent = xlatef('delta-vs', [S.delta.label], 'Δ vs {0}');
      note.title = xlatef('tip-delta-scan', [S.delta.label],
        'Size column shows the change since the previous scan of this folder ({0}), which is still in memory. Green = shrank, red = grew, a dash = outside the compared sample.');
      note.dataset.state = 'on';
      return;
    }
    if (S.delta.kind === 'history') {
      var d = (S.delta.rootTo || 0) - (S.delta.rootFrom || 0);
      note.textContent = xlatef('delta-folder', [fmtDelta(d)], 'Δ folder {0} · no per-row data');
      note.title = xlatef('tip-delta-history', [S.delta.label, fmtBytes(S.delta.rootFrom), fmtBytes(S.delta.rootTo)],
        'History has a previous record for this folder ({0}): {1} → {2}. History stores folder totals only, so the Size column cannot show a value per row. Scan this folder again to get per-row changes.');
      note.dataset.state = 'on';
      return;
    }
    note.textContent = xlate('delta-none', 'no previous scan');
    note.title = xlate('tip-delta-none', 'No earlier finished scan of this folder in memory, and no history record for it. Scan the folder again (or run `volundex scan` on it) and switch Δ Size back on to see growth and shrinkage.');
    note.dataset.state = 'none';
  }

  function setDelta(on, save) {
    S.delta.on = !!on;
    if (save !== false) storeSet(DELTA_KEY, S.delta.on ? '1' : '0');
    if (S.delta.on && S.ready && !S.delta.ready && !S.delta.busy) loadDeltaRef();
    // The Size header, its width and every pooled row change with the mode.
    buildTableHead();
    refreshTable();
    syncDelta();
    if (S.delta.on && S.delta.ready && S.delta.kind === 'none') {
      toast(xlate('toast-no-prev-scan', 'No previous scan of this folder to compare against'), 'bad');
    }
  }

  function loadDeltaRef() {
    if (!S.ready || !S.scanId) return;
    var gen = S.gen;
    S.delta.busy = true;
    S.delta.ready = false;
    S.delta.kind = 'loading';
    S.delta.map = null;
    syncDelta();
    apiGet('/scans/' + encodeURIComponent(S.scanId) + '/history?limit=50')
      .catch(function () { return []; })
      .then(function (hist) {
        if (gen !== S.gen) return;
        var pts = Array.isArray(hist) ? hist : [];
        var started = (S.scan && S.scan.started_unix) || 0;
        var prevPt = null;
        for (var i = pts.length - 1; i >= 0; i--) {
          var ts = (pts[i] && pts[i].ts) || 0;
          if (ts > 0 && (!started || ts <= started)) { prevPt = pts[i]; break; }
        }
        var ref = findPrevScan();
        if (ref) { loadPrevTree(ref, gen, prevPt); return; }
        S.delta.busy = false;
        S.delta.ready = true;
        if (prevPt) {
          S.delta.kind = 'history';
          S.delta.label = fmtDate(prevPt.ts);
          S.delta.ts = prevPt.ts || 0;
          S.delta.rootFrom = prevPt.size || 0;
          S.delta.rootTo = S.rootSize || 0;
        } else {
          S.delta.kind = 'none';
          S.delta.label = '';
          S.delta.ts = 0;
          S.delta.rootFrom = 0;
          S.delta.rootTo = 0;
        }
        syncDelta();
        if (S.delta.on) refreshTable();
      });
  }

  function loadPrevTree(ref, gen, prevPt) {
    apiFetch(API + '/scans/' + encodeURIComponent(ref.id) +
      '/tree?node=0&depth=' + FLAT_DEPTH + '&max_nodes=' + FLAT_LIMIT, { timeout: 60000 })
      .then(function (tree) {
        if (gen !== S.gen || !tree) return;
        var base = String(ref.path || '').replace(/[\\/]+$/, '');
        var map = {};
        var count = 0;
        (function walk(n, prefix, isRoot) {
          if (!n) return;
          // The response carries names, not paths. The reference scan's root
          // path is the one absolute prefix we have, so it seeds the walk and
          // every child is joined onto its parent's path.
          var path = isRoot ? (n.path || base || n.name || '') : joinPath(prefix, n.name || '');
          map[scanKey(path)] = n.size || 0;
          count++;
          var kids = n.children || [];
          for (var i = 0; i < kids.length; i++) walk(kids[i], path, false);
        })(tree, base, true);
        S.delta.busy = false;
        S.delta.ready = true;
        S.delta.kind = 'scan';
        S.delta.map = map;
        S.delta.label = ref.started_unix ? fmtDate(ref.started_unix) : xlate('previous-scan', 'previous scan');
        S.delta.ts = ref.started_unix || 0;
        S.delta.rootFrom = tree.size || 0;
        S.delta.rootTo = S.rootSize || 0;
        S.delta.nodes = count;
        syncDelta();
        if (S.delta.on) refreshTable();
      })
      .catch(function () {
        if (gen !== S.gen) return;
        S.delta.busy = false;
        S.delta.ready = true;
        if (prevPt && prevPt.ts) {
          S.delta.kind = 'history';
          S.delta.label = fmtDate(prevPt.ts);
          S.delta.ts = prevPt.ts || 0;
          S.delta.rootFrom = prevPt.size || 0;
          S.delta.rootTo = S.rootSize || 0;
        } else {
          S.delta.kind = 'none';
          S.delta.label = '';
        }
        syncDelta();
        if (S.delta.on) refreshTable();
        toast(xlate('toast-prev-scan-failed', 'Could not read the previous scan for comparison'), 'bad');
      });
  }

  // ----------------------------------------------------- expand by rule
  // Both commands expand from the scan root and stop at a fixed budget of
  // folders and branch requests, so a deep tree cannot turn one click into
  // thousands of fetches. Branches still load on demand and the tree list only
  // ever mounts the visible window of rows.
  function setXpStatus(text, title) {
    var box = $('xp-status');
    if (!box) return;
    box.textContent = text || '';
    box.title = title || text || '';
  }
  // Keep the expand-bar status text and its title in the active locale: the
  // default note is re-applied at boot, after every scan reset and on a
  // language switch, and a running expansion restates its progress.
  function xpStatusDefault() {
    var note = xlate('expand-note', 'Loads branches as needed; the DOM stays virtual.');
    setXpStatus(note, note);
  }
  function refreshXpStatus() {
    var job = S.expandJob;
    if (job && !job.done) {
      setXpStatus(xlatef('xp-progress', [fmtInt(job.added), fmtInt(job.asked)],
          'Expanding · {0} folders, {1} branch requests…'),
        xlate('xp-progress-title', 'The tree keeps rendering only the visible rows.'));
    } else {
      xpStatusDefault();
    }
  }

  function expandStart(kind, value) {
    if (!S.ready) { toast(xlate('toast-scan-first', 'Scan something first'), 'bad'); return; }
    if (S.expandJob && !S.expandJob.done) finishExpand(true);
    var job = { levels: 0, size: 0, added: 0, asked: 0, capped: false, done: false,
      busy: false, guard: 0, timer: 0, kind: kind };
    if (kind === 'levels') {
      job.levels = clamp(parseInt(value, 10) || 1, 1, EXPAND_MAX_LEVEL);
    } else {
      job.size = Math.max(0, parseInt(value, 10) || 0);
      if (!job.size) { toast(xlate('toast-enter-size', 'Enter a size such as 1G or 250M'), 'bad'); return; }
    }
    S.expandJob = job;
    setXpStatus(kind === 'levels'
        ? xlatef(job.levels === 1 ? 'xp-start-level-one' : 'xp-start-level-many', [job.levels],
          'Expanding {0} level' + (job.levels === 1 ? '' : 's') + '…')
        : xlatef('xp-start-size', [fmtBytes(job.size)], 'Expanding folders ≥ {0}…'),
      xlatef('xp-start-title', [EXPAND_MAX_FOLDERS, EXPAND_FETCH_CAP],
        'Loads branches on demand; capped at {0} folders and {1} requests.'));
    expandRun();
  }

  function expandRun() {
    var job = S.expandJob;
    if (!job || job.done || job.busy || !S.ready) return;
    job.busy = true;
    job.guard++;
    var added = 0, asked = 0, pending = 0;
    var stack = [{ id: 0, depth: 0 }];
    var seen = {};
    while (stack.length && job.added < EXPAND_MAX_FOLDERS) {
      var cur = stack.pop();
      if (seen[cur.id]) continue;
      seen[cur.id] = true;
      var e = S.children[cur.id];
      if (!e || !e.items.length) continue;
      for (var i = 0; i < e.items.length && job.added < EXPAND_MAX_FOLDERS; i++) {
        var n = e.items[i];
        if (!n.is_dir) continue;
        var level = cur.depth + 1;
        if (job.size > 0) {
          if ((n.size || 0) < job.size) continue;
        } else if (level > job.levels) {
          continue;
        }
        var kid = S.children[n.id];
        if (!S.expanded[n.id]) { S.expanded[n.id] = true; added++; job.added++; }
        if (!kid) {
          if (job.asked + asked < EXPAND_FETCH_CAP) { ensureChildren(n.id); asked++; }
          else job.capped = true;
        } else if (kid.loading) {
          pending++;
        } else if (!kid.complete) {
          if (job.asked + asked < EXPAND_FETCH_CAP) { fetchPage(kid, kid.items.length); asked++; }
          else { pending++; job.capped = true; }
        } else {
          stack.push({ id: n.id, depth: level });
        }
      }
    }
    job.asked += asked;
    job.busy = false;
    rebuildTree();
    if (job.added >= EXPAND_MAX_FOLDERS) job.capped = true;
    if (added || asked) {
      setXpStatus(xlatef('xp-progress', [fmtInt(job.added), fmtInt(job.asked)],
          'Expanding · {0} folders, {1} branch requests…'),
        xlate('xp-progress-title', 'The tree keeps rendering only the visible rows.'));
    }
    if ((!added && !asked && !pending) || job.guard > 80) { finishExpand(false); return; }
    clearTimeout(job.timer);
    job.timer = setTimeout(expandRun, asked || pending ? 200 : 60);
  }

  function finishExpand(cancelled) {
    var job = S.expandJob;
    if (!job || job.done) return;
    job.done = true;
    clearTimeout(job.timer);
    S.expandJob = null;
    var rows = (S.treeRows || []).length;
    var msg;
    if (!job.added) {
      msg = cancelled ? xlate('xp-stopped', 'Expansion stopped') :
        (job.size ? xlatef('xp-none-at-size', [fmtBytes(job.size)], 'No folder is at least {0}')
          : xlate('xp-nothing', 'Nothing left to expand'));
    } else {
      msg = xlatef(job.added === 1 ? 'xp-expanded-one' : 'xp-expanded-many', [fmtInt(job.added)],
          job.added === 1 ? 'Expanded {0} folder' : 'Expanded {0} folders') +
        (job.capped ? xlatef('xp-capped', [fmtInt(EXPAND_MAX_FOLDERS), fmtInt(EXPAND_FETCH_CAP)],
          ' (stopped at the ' + fmtInt(EXPAND_MAX_FOLDERS) + '-folder / ' +
          fmtInt(EXPAND_FETCH_CAP) + '-request cap)') : '') +
        ' · ' + xlatef('tree-count-rows', [fmtInt(rows)], '{0} rows');
    }
    setXpStatus(msg, xlatef('xp-status-title-suffix', [msg], msg + ' — the tree mounts only the rows on screen.'));
    if (!cancelled && job.added) toast(msg);
  }

  // ---------------------------------------------------------- group view
  function groupRows() {
    var d = S.dockData.ext;
    if (!d) return null;
    var rows = [];
    var byKey = {};
    S.groups.forEach(function (g) {
      var r = { key: g.key, label: groupLabel(g), swatch: g.swatch, bytes: 0, files: 0, exts: 0 };
      rows.push(r);
      byKey[g.key] = r;
    });
    var total = 0, exts = 0;
    d.list.forEach(function (e) {
      var r = byKey[groupOfExt(e.ext)] || byKey.other;
      if (!r) return;
      r.bytes += e.bytes || 0;
      r.files += e.files || 0;
      r.exts += 1;
      total += e.bytes || 0;
      exts += 1;
    });
    var max = 0;
    rows.forEach(function (r) { if (r.bytes > max) max = r.bytes; });
    return { rows: rows, total: total, max: max, exts: exts, capped: d.list.length >= 500 };
  }

  function renderGroups() {
    var d = groupRows();
    if (!d) return;
    var body = $('grp-body');
    if (!body) return;
    body.textContent = '';
    var active = S.filters.group;
    var frag = document.createDocumentFragment();
    d.rows.forEach(function (r, idx) {
      var tr = document.createElement('tr');
      if (idx % 2) tr.className = 'alt';
      if (r.key === active) tr.className = (tr.className ? tr.className + ' ' : '') + 'gsel';
      var td = el('td');
      var b = el('button', 'gbtn');
      b.type = 'button';
      b.dataset.group = r.key;
      b.setAttribute('aria-pressed', r.key === active ? 'true' : 'false');
      b.title = xlatef('grp-btn-title', [r.label, fmtBytes(r.bytes), fmtInt(r.files),
        r.key === active ? xlate('grp-btn-clear', 'Click to clear this filter.')
          : xlate('grp-btn-filter', 'Click to show only these files in the contents table.')],
        r.label + ' — ' + fmtBytes(r.bytes) + ' in ' + fmtInt(r.files) + ' files.');
      var sw = el('span', 'gsw');
      layout(sw).setProperty('--sw', r.swatch);
      sw.setAttribute('aria-hidden', 'true');
      b.appendChild(sw);
      b.appendChild(el('span', 'gname', r.label));
      td.appendChild(b);
      tr.appendChild(td);
      tr.appendChild(el('td', 'num', fmtBytes(r.bytes)));
      tr.appendChild(el('td', 'num', d.total ? fmtPct(100 * r.bytes / d.total) : '—'));
      var bc = el('td', 'barcell');
      bc.appendChild(barEl(d.max ? r.bytes / d.max : 0));
      tr.appendChild(bc);
      tr.appendChild(el('td', 'num', fmtInt(r.files)));
      tr.appendChild(el('td', 'num', fmtInt(r.exts)));
      frag.appendChild(tr);
    });
    body.appendChild(frag);
    var st = $('grp-state');
    st.hidden = d.exts > 0;
    if (!d.exts) st.textContent = xlate('grp-no-exts', 'No extensions in this scan.');
    $('grp-summary').textContent = xlatef('grp-summary', [fmtBytes(d.total), fmtInt(d.exts),
      d.capped ? xlate('grp-summary-capped', ' (first 500 — API cap)') : ''],
      fmtBytes(d.total) + ' · ' + fmtInt(d.exts) + ' extensions');
    setDockMeta(xlatef('grp-meta', [fmtBytes(d.total)], fmtBytes(d.total) + ' in 7 groups'),
      xlate('grp-meta-title', 'File-type groups over the whole scan. Logical bytes; the extension list is capped at 500 entries by the API.'),
      'groups');
    updateFilterSummary();
  }

  function renderGroupEditor() {
    var box = $('grp-fields');
    if (!box) return;
    box.textContent = '';
    S.groups.forEach(function (g) {
      if (g.key === 'other') return;
      var f = el('label', 'gfield');
      f.appendChild(el('span', null, groupLabel(g)));
      var ta = document.createElement('textarea');
      ta.className = 'input';
      ta.spellcheck = false;
      ta.value = g.exts.join(', ');
      ta.dataset.group = g.key;
      ta.setAttribute('aria-label', xlatef('grp-exts-aria', [groupLabel(g)], groupLabel(g) + ' extensions'));
      f.appendChild(ta);
      box.appendChild(f);
    });
  }

  function applyGroupEditor() {
    var tas = $('grp-fields').querySelectorAll('textarea[data-group]');
    var lists = {};
    var i, k;
    for (i = 0; i < tas.length; i++) {
      var key = tas[i].dataset.group;
      var raw = String(tas[i].value || '').split(/[\s,;]+/);
      var arr = [];
      for (k = 0; k < raw.length; k++) {
        var e = normExt(raw[k]);
        if (e && arr.indexOf(e) < 0) arr.push(e);
      }
      lists[key] = arr;
    }
    var win = {};
    S.groups.forEach(function (g) {
      if (lists[g.key]) lists[g.key].forEach(function (e) { win[e] = g.key; });
    });
    S.groups.forEach(function (g) {
      if (g.key === 'other') { g.exts = []; return; }
      var src = lists[g.key] || [];
      g.exts = src.filter(function (e) { return win[e] === g.key; });
    });
    buildGroupIndex();
    saveGroupTable();
    renderGroupEditor();
    renderGroups();
    refreshTable();
    $('grp-edit-state').textContent = xlatef('grp-saved', [fmtInt(Object.keys(S.extGroup).length)],
      'Saved — ' + fmtInt(Object.keys(S.extGroup).length) + ' extensions mapped.');
    toast(xlate('toast-groups-saved', 'File-type groups saved'));
  }

  function resetGroupTable() {
    askConfirm(xlate('confirm-groups-reset', 'Reset the file-type groups to the built-in defaults? Custom mappings will be lost.'),
      xlate('confirm-reset-yes', 'Reset'), xlate('confirm-cancel', 'Cancel'), resetGroupTableNow);
  }

  function resetGroupTableNow() {
    S.groups = GROUP_DEFAULTS.map(function (g) {
      return { key: g.key, label: g.label, swatch: g.swatch, exts: g.exts.slice() };
    });
    buildGroupIndex();
    saveGroupTable();
    renderGroupEditor();
    renderGroups();
    refreshTable();
    $('grp-edit-state').textContent = xlate('grp-defaults-restored', 'Defaults restored.');
    toast(xlate('toast-groups-reset', 'File-type groups reset to defaults'));
  }

  // ---------------------------------------------------------------- owners
  // The API annotates rows with their owner when asked (owner=1). A file row
  // already carries the owner of the folder that holds it, which is the same
  // rule report.cpp's owner column uses; when even that lookup failed the row
  // has an empty owner and is counted as Unresolved rather than guessed.
  function ownerOfItem(it) {
    if (it && it.owner) return it.owner;
    var e = S.focus ? S.children[S.focus.id] : null;
    var fo = e && e.node ? e.node.owner : '';
    return fo || '';
  }

  function currentFolderEntry() {
    if (!S.focus) return null;
    return S.children[S.focus.id] || null;
  }

  // One request fills the entry with owner-annotated rows. The page size is
  // what was already loaded, so paging does not regress.
  function refetchWithOwner(e) {
    var gen = S.gen;
    var n = Math.max(1, Math.min(PAGE, e.items.length || PAGE));
    var url = API + '/scans/' + encodeURIComponent(S.scanId) + '/children/' + e.id +
      '?limit=' + n + '&offset=0&sort=size&order=desc&owner=1';
    return apiFetch(url, { timeout: 60000 }).then(function (res) {
      if (gen !== S.gen) return;
      if (res.node) {
        e.node = normalizeNode(res.node);
        S.byId[e.node.id] = e.node;
        if (S.focus && S.focus.id === e.node.id) S.focus = e.node;
        if (e.node.id === 0) S.root = e.node;
      }
      registerNodes(e.id, exactShares(res));
      e.items = res.children || [];
      e.total = res.total || e.items.length;
      e.offset = e.items.length;
      e.complete = e.items.length >= e.total;
      e.ownerLoaded = true;
      renderTable();
      renderInspector();
    });
  }

  function loadOwners(force) {
    if (!S.ready) return;
    var e = currentFolderEntry();
    var st = $('own-state');
    if (!e) {
      st.textContent = xlate('own-open-folder', 'Open a folder to see who owns its contents.');
      st.hidden = false;
      return;
    }
    $('own-scope').textContent = S.focus.path || S.focus.name || '—';
    $('own-scope').title = xlate('tip-own-scope', 'Space in this folder, grouped by owner');
    if (!force && S.dockData.owners && S.dockData.owners.for === S.focus.id) { renderOwners(); return; }
    if (!S.wantOwner) {
      // Ask every later page for owners too, and remember the choice: the
      // Owner column is worth its ~50 us per row once the user has asked for
      // the Owners view, and a reload should not silently lose it.
      S.wantOwner = true;
      storeSet('volundex.wantOwner', '1');
    }
    if (e.items.length && e.items[0].owner !== undefined) { renderOwners(); return; }
    st.textContent = xlate('own-resolving', 'Resolving owners from the file system…');
    st.hidden = false;
    $('own-body').textContent = '';
    refetchWithOwner(e).then(function () {
      if (S.dockTab === 'owners') renderOwners();
      if (S.loadPhase) bumpLoad();
    }).catch(function (err) {
      st.textContent = xlatef('own-failed', [err.message], 'Could not resolve owners: {0}');
      st.hidden = false;
    });
  }

  function renderOwners() {
    var e = currentFolderEntry();
    if (!e || !S.focus) return;
    var map = {}, order = [];
    var total = 0, unresolved = 0;
    for (var i = 0; i < e.items.length; i++) {
      var it = e.items[i];
      var o = ownerOfItem(it);
      if (!o) unresolved++;
      var key = o || '\u0000';
      var g = map[key];
      if (!g) {
        g = map[key] = { owner: o, size: 0, alloc: 0, files: 0, dirs: 0, rows: 0 };
        order.push(key);
      }
      g.size += it.size || 0;
      g.alloc += it.alloc || 0;
      g.rows += 1;
      if (it.is_dir) { g.dirs += 1; g.files += it.files || 0; }
      else { g.files += 1; }
      total += it.size || 0;
    }
    var list = [];
    for (var k = 0; k < order.length; k++) list.push(map[order[k]]);
    list.sort(function (a, b) { return b.size - a.size; });
    var max = list.length ? list[0].size : 0;

    var body = $('own-body');
    body.textContent = '';
    var frag = document.createDocumentFragment();
    list.forEach(function (g, idx) {
      var tr = document.createElement('tr');
      if (idx % 2) tr.className = 'alt';
      var unres = xlate('own-unresolved-label', 'Unresolved');
      var nm = el('td', 'path', g.owner || unres);
      nm.title = g.owner || xlate('tip-own-unresolved', 'Owner could not be resolved: an unmapped SID, a denied ACL, or a volume without security data');
      tr.appendChild(nm);
      tr.appendChild(el('td', 'num', fmtBytes(g.size)));
      var share = total ? 100 * g.size / total : 0;
      tr.appendChild(el('td', 'num', total ? fmtPct(share) : '—'));
      var bc = el('td', 'barcell');
      bc.appendChild(barEl(max ? g.size / max : 0));
      tr.appendChild(bc);
      tr.appendChild(el('td', 'num', fmtInt(g.files)));
      tr.appendChild(el('td', 'num', fmtInt(g.dirs)));
      tr.title = xlatef('own-row-title', [g.owner || unres, fmtInt(g.rows), fmtBytes(g.size),
        S.price > 0 ? xlatef('own-row-est', [fmtMoney(costOf(g.alloc))], ' · est. {0}') : ''],
        (g.owner || unres) + ' · ' + fmtInt(g.rows) + ' items · ' + fmtBytes(g.size));
      frag.appendChild(tr);
    });
    body.appendChild(frag);

    var st = $('own-state');
    st.hidden = list.length > 0;
    if (!list.length) st.textContent = xlate('own-no-rows', 'No rows loaded in this folder yet.');
    var partial = e.items.length < e.total
      ? xlatef('own-partial', [fmtInt(e.items.length), fmtInt(e.total)], ' · {0} of {1} rows loaded')
      : '';
    $('own-summary').textContent = xlatef(list.length === 1 ? 'own-summary-one' : 'own-summary',
      [fmtInt(list.length), fmtBytes(total), partial,
        unresolved ? xlatef('own-summary-unresolved', [fmtInt(unresolved)], ' · {0} unresolved') : ''],
      fmtInt(list.length) + (list.length === 1 ? ' owner · ' : ' owners · ') + fmtBytes(total));
    S.dockData.owners = { for: S.focus.id, list: list, total: total, unresolved: unresolved };
    setDockMeta(xlatef(list.length === 1 ? 'own-meta-one' : 'own-meta',
        [fmtInt(list.length), fmtBytes(total)],
        fmtInt(list.length) + (list.length === 1 ? ' owner · ' : ' owners · ') + fmtBytes(total)),
      xlate('own-meta-title', 'Space in this folder grouped by owner. The percentage column is of the folder, not of the volume; ' +
        'owners have no quota column because the API exposes no quota data.'), 'owners');
  }

  // ================================================== multi-root comparison
  // A scan over several targets is served as one tree under a virtual root
  // literally named "(multi)"; its direct children are the scanned roots, each
  // named with its full path. The strip compares them side by side: size,
  // files and share of the whole scan, sortable, each row a jump into that
  // root. A defensive secondary test accepts a merged tree whose root was
  // renamed, so the strip never depends on one magic string alone.
  function isMultiRoot() {
    if (!S.root || !S.ready) return false;
    if (S.root.name === '(multi)') return true;
    var e = S.children[0];
    if (!e) return false;
    var roots = 0;
    for (var i = 0; i < e.items.length; i++) {
      var n = e.items[i];
      if (n.is_dir && /^[A-Za-z]:[\\/]/.test(n.name || '')) roots++;
    }
    return roots > 1;
  }

  function multiRootRows() {
    var e = S.children[0];
    if (!e) return [];
    return e.items.filter(function (n) { return n.is_dir; });
  }

  function renderMultiStrip() {
    var strip = $('multi-strip');
    if (!strip) return;
    if (!isMultiRoot()) { strip.hidden = true; return; }
    var roots = multiRootRows();
    if (roots.length < 2) { strip.hidden = true; return; }

    var total = 0;
    for (var i = 0; i < roots.length; i++) total += roots[i].size || 0;
    if (!total) total = S.rootSize || 1;
    var key = S.multiSort.key;
    var dir = S.multiSort.order === 'asc' ? 1 : -1;
    var ordered = roots.slice().sort(function (a, b) {
      var r;
      if (key === 'name') {
        var an = (a.name || '').toLowerCase();
        var bn = (b.name || '').toLowerCase();
        r = an < bn ? -1 : an > bn ? 1 : 0;
      } else if (key === 'files') {
        r = (a.files || 0) - (b.files || 0);
      } else {
        r = (a.size || 0) - (b.size || 0);   // size and pct order the same way
      }
      if (!r) r = (a.name || '') < (b.name || '') ? -1 : 1;
      return r * dir;
    });

    var max = 0;
    for (var j = 0; j < ordered.length; j++) max = Math.max(max, ordered[j].size || 0);
    var body = $('multi-strip-rows');
    body.textContent = '';
    var frag = document.createDocumentFragment();
    var focusId = S.focus ? S.focus.id : -1;
    ordered.forEach(function (n, idx) {
      var row = el('div', 'ms-row' + (idx % 2 ? ' alt' : ''));
      row.dataset.id = n.id;
      // The row the current folder belongs to (or IS) gets the location tint.
      if (focusId >= 0 && (focusId === n.id || isAncestor(n.id, focusId))) row.classList.add('here');
      var open = el('button', 'ms-name', n.name || xlate('root-label', '(root)'));
      open.type = 'button';
      open.title = xlatef('root-open-title', [n.name || xlate('root-label', '(root)')],
        (n.name || '(root)') + ' — open this root in the tree');
      row.appendChild(open);
      row.appendChild(el('span', 'ms-cell num', fmtBytes(n.size)));
      row.appendChild(el('span', 'ms-cell num', fmtInt(n.files)));
      row.appendChild(el('span', 'ms-cell num',
        fmtPct(total ? (100 * (n.size || 0) / total) : 0)));
      var bc = el('span', 'ms-bar');
      var b = el('span', 'bar');
      var f = el('i');
      layout(f).width = (max ? clamp((n.size || 0) / max * 100, 0, 100) : 0).toFixed(2) + '%';
      b.appendChild(f);
      bc.appendChild(b);
      row.appendChild(bc);
      frag.appendChild(row);
    });
    body.appendChild(frag);

    // Sort buttons state
    var head = $('multi-strip-head');
    if (head) {
      var btns = head.querySelectorAll('.ms-sort');
      for (var bi = 0; bi < btns.length; bi++) {
        var bk = btns[bi].dataset.msort;
        var on = bk === key;
        btns[bi].setAttribute('aria-sort', on ? (dir === 1 ? 'ascending' : 'descending') : 'none');
        btns[bi].classList.toggle('on', on);
      }
    }
    var count = $('multi-strip-count');
    if (count) {
      count.textContent = xlatef(roots.length === 1 ? 'roots-one' : 'roots-many', [fmtInt(roots.length)],
        roots.length === 1 ? '{0} root' : '{0} roots');
      count.title = xlate('tip-roots-row', 'Each row is one scanned root; click a row to open it');
    }
    strip.hidden = false;
  }

  // ------------------------------------------------------------ age cut points
  function ageWord(d) {
    d = Math.max(1, Math.round(d));
    if (d > 60 && d % 365 === 0) {
      var y = d / 365;
      return xlatef(y === 1 ? 'age-year' : 'age-years', [y], y === 1 ? '{0} year' : '{0} years');
    }
    if (d > 60 && d % 30 === 0) {
      var m = d / 30;
      return xlatef(m === 1 ? 'age-month' : 'age-months', [m], m === 1 ? '{0} month' : '{0} months');
    }
    return xlatef(d === 1 ? 'age-day' : 'age-days', [d], d === 1 ? '{0} day' : '{0} days');
  }

  // The groups in the reader's language; the server names them in English.
  function ageLabels() {
    var b = S.ageBounds, out = [];
    out.push('< ' + ageWord(b[0]));
    for (var i = 1; i < b.length; i++) out.push(ageWord(b[i - 1]) + ' – ' + ageWord(b[i]));
    out.push('≥ ' + ageWord(b[b.length - 1]));
    return out;
  }
  function agePreview() {
    return ageLabels().join(' · ');
  }

  function renderAgeHint() {
    var h = $('age-hint');
    if (h) h.textContent = agePreview();
  }

  function ageCutsMessage(msg) {
    var box = $('age-cuts-err');
    if (!box) {
      if (!msg) return;
      box = el('span', 'field-err');
      box.id = 'age-cuts-err';
      box.setAttribute('role', 'alert');
      layout(box).color = 'var(--err, #c0392b)';
      layout(box).fontSize = '11px';
      layout(box).marginLeft = 'var(--space-2)';
      var anchor = $('age-hint');
      var host = anchor && anchor.parentNode ? anchor.parentNode
        : ($('age-b4') && $('age-b4').parentNode ? $('age-b4').parentNode.parentNode : null);
      if (host && anchor) host.insertBefore(box, anchor.nextSibling);
      else if (host) host.appendChild(box);
    }
    if (msg) { box.textContent = msg; box.hidden = false; }
    else { box.textContent = ''; box.hidden = true; }
  }

  function clearAgeErrors() {
    ['age-b1', 'age-b2', 'age-b3', 'age-b4'].forEach(function (id) {
      var an = $(id);
      if (!an) return;
      an.classList.remove('bad');
      an.removeAttribute('aria-invalid');
      an.removeAttribute('aria-describedby');
    });
    ageCutsMessage('');
  }

  function syncAgeInputs() {
    for (var i = 0; i < 4; i++) {
      var n = $('age-b' + (i + 1));
      if (!n) continue;
      n.value = String(S.ageBounds[i]);
    }
    clearAgeErrors();
    renderAgeHint();
  }

  function readAgeInputs() {
    var b = [];
    var bad = false;
    for (var i = 0; i < 4; i++) {
      var n = $('age-b' + (i + 1));
      var v = n ? parseInt(n.value, 10) : NaN;
      var ok = v > 0 && v <= 365000 && (i === 0 || (!bad && v > b[i - 1]));
      if (n) {
        n.classList.toggle('bad', !ok);
        if (ok) {
          n.removeAttribute('aria-invalid');
          n.removeAttribute('aria-describedby');
        } else {
          n.setAttribute('aria-invalid', 'true');
          n.setAttribute('aria-describedby', 'age-cuts-err');
        }
      }
      if (!ok) { bad = true; continue; }
      b.push(v);
    }
    if (bad || b.length !== 4) {
      ageCutsMessage(xlate('toast-age-cuts', 'Cut points must be whole days, in ascending order'));
      return null;
    }
    ageCutsMessage('');
    S.ageBounds = b;
    storeSet('volundex.ageBounds', b.join(','));
    renderAgeHint();
    return b;
  }

  // ------------------------------------------------------------ saved prefs
  // Every new control persists here: the group table, the three view filters
  // (with the literal text typed for the threshold, so a reload does not
  // round it through fmtBytes), the price and currency, and the age cut
  // points. All of it is per-browser, which is the same contract the column
  // widths and pane sizes already have.
  function loadViewPrefs() {
    loadGroupTable();
    var f = storeGet('volundex.filters.v2', '');
    if (f) {
      try {
        var v = JSON.parse(f);
        if (v) {
          S.filters.group = typeof v.group === 'string' ? v.group : '';
          S.filters.hideEmpty = !!v.hideEmpty;
          S.filters.minSize = Math.max(0, parseInt(v.minSize, 10) || 0);
          S.filters.minText = typeof v.minText === 'string' ? v.minText : '';
          if (S.filters.minSize > 0 && !S.filters.minText) S.filters.minText = fmtBytes(S.filters.minSize);
        }
      } catch (e) {}
    }
    if (S.filters.group && !groupByKey(S.filters.group)) S.filters.group = '';
    var p = parseFloat(storeGet('volundex.price', '0'));
    S.price = isFinite(p) && p > 0 ? p : 0;
    var cur = storeGet('volundex.currency', '$');
    S.currency = cur ? String(cur).slice(0, 3) : '$';
    S.wantOwner = storeGet('volundex.wantOwner', '') === '1';
    var b = storeGet('volundex.ageBounds', '');
    if (b) {
      var parts = String(b).split(',');
      var arr = [];
      var ok = parts.length === 4;
      for (var i = 0; ok && i < 4; i++) {
        var n = parseInt(parts[i], 10);
        if (!(n > 0) || n > 365000 || (i > 0 && n <= arr[i - 1])) ok = false;
        else arr.push(n);
      }
      if (ok) S.ageBounds = arr;
    }
  }

  function syncViewControls() {
    fillGroupSelect();
    var cb = $('flt-hideempty');
    if (cb) cb.checked = !!S.filters.hideEmpty;
    var ms = $('flt-minsize');
    if (ms) ms.value = S.filters.minText || '';
    var pr = $('cost-rate');
    if (pr) pr.value = S.price > 0 ? String(S.price) : '';
    var cu = $('cost-cur');
    if (cu) cu.value = S.currency;
    syncAgeInputs();
  }

  function applyGroupFilter(key) {
    key = key || '';
    if (S.filters.group === key) return;
    S.filters.group = key;
    persistFilters();
    refreshTable();
    renderGroups();
  }

  function setPriceFrom(text) {
    var v = parseFloat(String(text || '').replace(/[^0-9.]/g, ''));
    if (!isFinite(v) || v < 0) v = 0;
    var had = S.price;
    S.price = v > 1e9 ? 0 : v;
    storeSet('volundex.price', String(S.price));
    if ((had > 0) !== (S.price > 0)) {
      // The column appears or disappears with the price, so the head, the
      // column tracks and the pooled rows all have to be rebuilt.
      buildTableHead();
    }
    refreshTable();
    updateStatus();
  }

  // ====================================================== search history
  // The find box remembers the last 20 queries with timestamps, and any query
  // can be pinned; pins ride above the history and both survive a reload.
  // Everything lives in localStorage under its own versioned key, parsed
  // defensively because it is untrusted input.
  function parseSearchStore(key, cap) {
    var raw = storeGet(key, '');
    if (!raw) return [];
    var v;
    try { v = JSON.parse(raw); } catch (e) { return []; }
    if (!Array.isArray(v)) return [];
    var out = [];
    for (var i = 0; i < v.length && out.length < cap; i++) {
      var e = v[i];
      if (!e || typeof e.q !== 'string') continue;
      var q = e.q.trim();
      if (!q || q.length > 200) continue;
      out.push({ q: q, ts: Number(e.ts) || 0 });
    }
    return out;
  }

  function loadSearchStore() {
    S.searchHist = parseSearchStore(SEARCH_HIST_KEY, SEARCH_HIST_MAX);
    S.searchPins = parseSearchStore(SEARCH_PIN_KEY, 24);
  }

  function saveSearchStore() {
    storeSet(SEARCH_HIST_KEY, JSON.stringify(S.searchHist));
    storeSet(SEARCH_PIN_KEY, JSON.stringify(S.searchPins));
  }

  // Called when a query actually ran and returned: re-running a query moves it
  // to the front with a fresh timestamp, so the list stays a history.
  function rememberSearch(q) {
    q = String(q || '').trim();
    if (!q) return;
    var ts = Date.now();
    S.searchHist = S.searchHist.filter(function (h) { return h.q !== q; });
    S.searchHist.unshift({ q: q, ts: ts });
    S.searchHist = S.searchHist.slice(0, SEARCH_HIST_MAX);
    saveSearchStore();
  }

  function isPinnedSearch(q) {
    for (var i = 0; i < S.searchPins.length; i++) if (S.searchPins[i].q === q) return true;
    return false;
  }

  function togglePinSearch(q) {
    q = String(q || '').trim();
    if (!q) return;
    if (isPinnedSearch(q)) {
      S.searchPins = S.searchPins.filter(function (p) { return p.q !== q; });
    } else {
      S.searchPins = S.searchPins.filter(function (p) { return p.q !== q; });
      S.searchPins.unshift({ q: q, ts: Date.now() });
      S.searchPins = S.searchPins.slice(0, 24);
      if (S.searchHist.length > SEARCH_HIST_MAX) S.searchHist = S.searchHist.slice(0, SEARCH_HIST_MAX);
    }
    saveSearchStore();
    if (S.fhOpen) renderSearchPop();
  }

  function clearSearchHistory() {
    S.searchHist = [];
    saveSearchStore();
    toast(xlate('toast-history-cleared', 'Search history cleared — pinned searches stay'));
    if (S.fhOpen) renderSearchPop();
  }

  function relTime(ts) {
    if (!ts) return '';
    var d = Date.now() - ts;
    if (d < 45 * 1000) return xlate('rel-just-now', 'just now');
    if (d < 60 * 60 * 1000) return xlatef('rel-m', [Math.round(d / 60000)], '{0} m ago');
    if (d < 24 * 60 * 60 * 1000) return xlatef('rel-h', [Math.round(d / 3600000)], '{0} h ago');
    if (d < 7 * 24 * 60 * 60 * 1000) return xlatef('rel-d', [Math.round(d / 86400000)], '{0} d ago');
    var dt = new Date(ts);
    return dt.getFullYear() + '-' + pad2(dt.getMonth() + 1) + '-' + pad2(dt.getDate());
  }

  function renderSearchPop() {
    var pop = $('find-hist');
    if (!pop) return;
    pop.textContent = '';
    var hd = el('div', 'fh-hd');
    hd.appendChild(el('span', 'fh-title', xlate('fh-title', 'Search history')));
    var clear = el('button', 'ibtn fh-clear', xlate('fh-clear', 'Clear history'));
    clear.type = 'button';
    clear.disabled = S.searchHist.length === 0;
    clear.title = xlate('tip-search-clear', 'Remove every remembered query — pinned searches stay');
    clear.addEventListener('click', function (ev) {
      ev.stopPropagation();
      clearSearchHistory();
    });
    hd.appendChild(clear);
    pop.appendChild(hd);

    S.fhItems = [];
    var rows = [];
    if (S.searchPins.length) {
      var pk = el('div', 'fh-group-k', xlate('fh-pinned', 'Pinned'));
      pop.appendChild(pk);
      S.searchPins.forEach(function (p) { rows.push({ h: p, pinned: true }); });
    }
    if (S.searchHist.length) {
      var rk = el('div', 'fh-group-k', xlate('fh-recent', 'Recent'));
      pop.appendChild(rk);
      S.searchHist.forEach(function (h) {
        if (!isPinnedSearch(h.q)) rows.push({ h: h, pinned: false });
      });
    }
    rows.forEach(function (row) { addSearchPopRow(pop, row.h, row.pinned); });
    if (!rows.length) {
      pop.appendChild(el('div', 'fh-empty',
        xlate('fh-empty', 'No searches yet. Run one and it is remembered here with its time.')));
    }
  }

  function addSearchPopRow(pop, h, pinned) {
    var row = el('div', 'fh-item' + (pinned ? ' pinned' : ''));
    row.setAttribute('role', 'option');
    row.setAttribute('aria-selected', 'false');
    row.tabIndex = -1;
    row.dataset.q = h.q;
    var star = el('span', 'fh-star', pinned ? '★' : '');
    star.setAttribute('aria-hidden', 'true');
    row.appendChild(star);
    row.appendChild(el('span', 'fh-q', h.q));
    if (!pinned) {
      var ts = el('span', 'fh-ts', relTime(h.ts));
      ts.title = h.ts ? fmtDateFull(h.ts / 1000) : '';
      row.appendChild(ts);
    }
    var pinWord = pinned ? xlate('word-unpin', 'Unpin') : xlate('word-pin', 'Pin');
    var pin = el('button', 'fh-pin', pinWord);
    pin.type = 'button';
    pin.setAttribute('aria-label', xlatef('fh-pin-aria', [pinWord, h.q],
      (pinned ? 'Unpin search ' : 'Pin search ') + h.q));
    pin.setAttribute('aria-pressed', pinned ? 'true' : 'false');
    pin.title = xlatef('tip-search-pin', [pinned ? xlate('word-unpin', 'Unpin') : xlate('word-pin', 'Pin')],
      '{0} this search (P when the row is focused)');
    pin.addEventListener('click', function (ev) {
      ev.stopPropagation();
      togglePinSearch(h.q);
    });
    row.appendChild(pin);
    row.title = xlatef('tip-search-row', [h.q], '{0} — Enter runs this search, P pins or unpins it');
    row.addEventListener('click', function (ev) {
      if (ev.target.closest('.fh-pin')) return;
      runHistoryQuery(h.q);
    });
    row.addEventListener('keydown', function (ev) { searchPopRowKey(ev, row); });
    pop.appendChild(row);
    S.fhItems.push(row);
    return row;
  }

  function runHistoryQuery(q) {
    setSearchPop(false);
    var input = $('find-q');
    if (!input) return;
    input.value = q;
    if (S.mode === 'grep') S.mode = 'search';
    runFind();
  }

  function searchPopRowKey(ev, row) {
    var items = S.fhItems;
    var i = items.indexOf(row);
    switch (ev.key) {
      case 'ArrowDown': {
        ev.preventDefault();
        var nx = items[(i + 1) % items.length] || row;
        if (nx) nx.focus();
        break;
      }
      case 'ArrowUp': {
        ev.preventDefault();
        var pv = items[(i - 1 + items.length) % items.length] || row;
        if (pv) pv.focus();
        break;
      }
      case 'Home': ev.preventDefault(); if (items[0]) items[0].focus(); break;
      case 'End': ev.preventDefault(); if (items.length) items[items.length - 1].focus(); break;
      case 'Enter':
      case ' ':
        ev.preventDefault();
        runHistoryQuery(row.dataset.q);
        break;
      case 'p':
      case 'P':
        ev.preventDefault();
        togglePinSearch(row.dataset.q);
        break;
      case 'Tab':
        setSearchPop(false);
        break;
      case 'Escape':
        ev.preventDefault();
        setSearchPop(false);
        var q = $('find-q');
        if (q) q.focus();
        break;
      default: break;
    }
  }

  function setSearchPop(on) {
    var pop = $('find-hist'), btn = $('find-hist-btn');
    if (!pop) return;
    if (on) renderSearchPop();
    pop.hidden = !on;
    S.fhOpen = !!on;
    if (btn) btn.setAttribute('aria-expanded', on ? 'true' : 'false');
    if (on) {
      var first = pop.querySelector('.fh-item');
      if (first) first.focus();
      else { pop.tabIndex = -1; pop.focus(); }
    }
  }

  // -------------------------------------------------------------------- dock
  function selectDock(tab) {
    S.dockTab = tab;
    $('dock-body').setAttribute('aria-labelledby', 'tab-' + tab);
    var tabs = ['extensions', 'groups', 'owners', 'ages', 'top', 'dupes', 'diff', 'history'];
    tabs.forEach(function (t) {
      var btn = $('tab-' + t), panel = $('panel-' + t);
      var on = t === tab;
      if (btn) { btn.setAttribute('aria-selected', on ? 'true' : 'false'); btn.tabIndex = on ? 0 : -1; }
      if (panel) panel.hidden = !on;
    });
    // Each tab owns its footer figure; restoring it avoids the last tab's
    // number hanging under a panel that has not loaded yet.
    var meta = S.dockMeta[tab];
    var dm = $('dock-meta');
    if (dm) { dm.textContent = meta ? meta.text : ''; dm.title = meta ? meta.title : ''; }
    var selTab = $('tab-' + tab);
    if (selTab && selTab.scrollIntoView) {
      try { selTab.scrollIntoView({ block: 'nearest', inline: 'nearest' }); } catch (e) {}
    }
    loadDock(tab);
  }

  function setDockMeta(text, title, tab) {
    // Panels render whether or not they are the visible tab, so the footer
    // figure is stored against the tab it describes and only written to the
    // bar when that tab is the current one.
    var key = tab || S.dockTab;
    S.dockMeta[key] = { text: text || '', title: title || text || '' };
    if (key !== S.dockTab) return;
    var m = $('dock-meta');
    if (m) { m.textContent = text || ''; m.title = title || text || ''; }
  }

  function clearDock() {
    ['ext-body', 'age-body', 'top-body', 'dup-body', 'diff-body', 'grp-body', 'own-body'].forEach(function (id) {
      var n = $(id); if (n) n.textContent = '';
    });
    $('dock-meta').textContent = '';
    $('dock-meta').title = '';
    S.dockMeta = {};
    $('grp-summary').textContent = '';
    $('own-summary').textContent = '';
    $('own-scope').textContent = '—';
    $('dup-summary').textContent = '';
    $('diff-summary').textContent = '';
    setDockIdleStates();
  }

  // The empty-state sentence each dock panel shows before a scan finishes.
  // Factored out so a language switch can repaint them without clearing data.
  function setDockIdleStates() {
    $('ext-state').textContent = xlate('dstate-ext', 'Extensions appear after a scan finishes.');
    $('ext-state').hidden = false;
    $('grp-state').textContent = xlate('dstate-grp', 'Available when the scan finishes.');
    $('grp-state').hidden = false;
    $('own-state').textContent = xlate('dstate-own', 'Owner names arrive from the API when it can resolve them; a file with no owner of its own is counted against the folder that holds it.');
    $('own-state').hidden = false;
    $('age-state').textContent = xlate('dstate-age', 'Age buckets appear after a scan finishes.');
    $('age-state').hidden = false;
    $('top-state').textContent = xlate('dstate-top', 'The largest files appear after a scan finishes.');
    $('top-state').hidden = false;
    $('dup-state').textContent = xlate('dstate-dup', 'Hashes same-size candidates on demand; nothing is read until you ask.');
    $('dup-state').hidden = false;
    $('diff-state').textContent = xlate('dstate-diff', 'Snapshots record per-folder totals so two points in time can be compared.');
    $('diff-state').hidden = false;
  }

  function loadDock(tab) {
    // History / Schedules is global read-only state, so it loads before any
    // scan has finished.
    if (tab === 'history') { loadHistoryPanel(false); return; }
    if (!S.ready) return;
    if (tab === 'extensions') loadExtensions();
    else if (tab === 'groups') loadGroups();
    else if (tab === 'owners') loadOwners(false);
    else if (tab === 'ages') loadAges();
    else if (tab === 'top') loadTop();
    else if (tab === 'diff') loadSnapshots().then(renderDiffState);
  }

  // One request feeds both the Extensions table and the Groups legend; the
  // promise is cached so switching tabs cannot fire a second scan of the tree.
  function fetchExtensions() {
    if (S.dockData.ext) return Promise.resolve(S.dockData.ext);
    if (S.dockData.extP) return S.dockData.extP;
    var gen = S.gen;
    var p = apiFetch(API + '/scans/' + encodeURIComponent(S.scanId) + '/extensions?limit=500', { timeout: 45000 })
      .then(function (r) {
        if (gen !== S.gen) return null;
        var total = 0, max = 1;
        var list = r.extensions || [];
        list.forEach(function (e) { total += e.bytes; if (e.bytes > max) max = e.bytes; });
        S.dockData.ext = { list: list, total: total, max: max };
        return S.dockData.ext;
      });
    S.dockData.extP = p;
    p.catch(function () { S.dockData.extP = null; });
    return p;
  }

  function loadExtensions() {
    if (S.dockData.ext) { renderExtensions(); return; }
    fetchExtensions().then(function (d) {
      if (!d) return;
      renderExtensions();
      if (S.loadPhase) bumpLoad();
    }).catch(function (e) {
      $('ext-state').textContent = e.message;
      $('ext-state').hidden = false;
      if (S.loadPhase) bumpLoad();
    });
  }

  // Groups share the extension table: the legend is a regrouping of it, so a
  // scan is read once no matter which of the two panels is open.
  function loadGroups() {
    if (!S.ready) return;
    if (S.dockData.ext) { renderGroups(); return; }
    fetchExtensions().then(function (d) {
      if (!d) return;
      renderExtensions();
      renderGroups();
      if (S.loadPhase) bumpLoad();
    }).catch(function (e) {
      $('grp-state').textContent = xlatef('ext-error', [e.message], 'Could not read the extension table: {0}');
      $('grp-state').hidden = false;
    });
  }

  function renderExtensions() {
    var d = S.dockData.ext;
    if (!d) return;
    var body = $('ext-body');
    body.textContent = '';
    $('ext-state').hidden = d.list.length > 0;
    var frag = document.createDocumentFragment();
    d.list.forEach(function (e, i) {
      var tr = document.createElement('tr');
      if (i % 2) tr.className = 'alt';
      var extTd = el('td', 'path', e.ext || xlate('ext-none', '(none)'));
      extTd.title = e.ext || xlate('ext-none', '(none)');
      tr.appendChild(extTd);
      tr.appendChild(el('td', 'num', fmtBytes(e.bytes)));
      var bc = el('td', 'barcell');
      bc.appendChild(barEl(d.total ? e.bytes / d.total : 0));
      tr.appendChild(bc);
      tr.appendChild(el('td', 'num', fmtInt(e.files)));
      frag.appendChild(tr);
    });
    body.appendChild(frag);
    setDockMeta(xlatef('ext-meta', [fmtInt(d.list.length), fmtBytes(d.total)],
        fmtInt(d.list.length) + ' extensions · ' + fmtBytes(d.total)),
      xlate('ext-meta-title', 'Extensions by total logical size across the whole scan'), 'extensions');
  }

  // Both views use the same response and cut points. A stale response
  // from a previous scan or a previous edit cannot overwrite a newer set.
  function loadCore() {
    loadAges(false, true);
  }
  function renderCore() {
    var box = $('core-sample'), bar = $('cs-bar'), key = $('cs-key');
    if (!box || !S.core) return;
    var labels = ageLabels();
    var total = S.core.reduce(function (s, b) { return s + (b.bytes || 0); }, 0);
    box.hidden = !total;
    bar.textContent = '';
    key.textContent = '';
    for (var i = 4; i >= 0 && total; i--) {
      var b = S.core[i];
      if (!b.bytes) continue;
      var name = labels[i];
      var seg = el('span', 'cs-seg cs-' + (i + 1));
      layout(seg).flexGrow = String(Math.max(b.bytes / total, 0.002) * 1000);
      seg.title = xlatef('core-age-tip', [name, fmtBytes(b.bytes), fmtInt(b.files), fmtPct(b.bytes / total * 100)], '{0}: {1} in {2} files ({3})');
      bar.appendChild(seg);
      // The entry below the strip is the control: big enough to hit however
      // small the share is, and the one the keyboard and a screen reader meet.
      var k = el('button', 'cs-item');
      k.type = 'button';
      k.title = seg.title;
      k.setAttribute('aria-label', seg.title);
      k.addEventListener('click', openAges);
      k.appendChild(el('i', 'cs-' + (i + 1)));
      k.appendChild(document.createTextNode(name + ' '));
      k.appendChild(el('b', null, fmtBytes(b.bytes)));
      key.appendChild(k);
    }
  }
  function openAges() {
    if (dockIsCollapsed()) $('dock-toggle').click();
    selectDock('ages');
  }
  function dockIsCollapsed() {
    var d = $('dock');
    return !!d && d.classList.contains('collapsed');
  }

  // ---- drives: the start page offers them, the status bar shows what is free
  function loadDrives() {
    return apiGet('/drives').then(function (r) {
      S.drives = r.drives || [];
      S.home = r.home || '';
      renderDrives();
      syncWelcomeShortcuts();
    }).catch(function () {});
  }
  function renderDrives() {
    var box = $('drives');
    if (box) {
      box.textContent = '';
      (S.drives || []).forEach(function (d) {
        var b = el('button', 'drive');
        b.type = 'button';
        b.title = xlatef('tip-chip-scan', [d.path], 'One click — scan {0}');
        b.appendChild(el('span', 'drive-name', (d.label || xlate('drive-unnamed', 'Local disk')) + ' (' + d.path.replace(/\\$/, '') + ')'));
        b.appendChild(el('span', 'drive-free', xlatef('drive-free', [fmtBytes(d.free), fmtBytes(d.capacity)], '{0} free of {1}')));
        b.appendChild(barEl(1 - d.free / d.capacity));
        b.addEventListener('click', function () { $('scan-path').value = d.path; startScan(); });
        box.appendChild(b);
      });
// A drive with a card needs no chip as well.
      Array.prototype.forEach.call(document.querySelectorAll('.chipbtn[data-path]:not([id])'), function (b) {
        b.hidden = (S.drives || []).some(function (d) { return d.path === b.dataset.path; });
      });
    }
    var free = $('st-free'), p = String((S.scan && S.scan.path) || '').slice(0, 2).toUpperCase();
    var hit = (S.drives || []).filter(function (d) { return d.path.slice(0, 2).toUpperCase() === p; })[0];
    if (free) free.textContent = hit && S.scan ? fmtBytes(hit.free) : '—';
  }

  function loadAges(force, summaryOnly) {
    var key = S.ageBounds.join(',');
    if (!force && S.dockData.ages && S.dockData.ages.key === key) { if (!summaryOnly) renderAges(); return; }
    var gen = S.gen;
    // Cut points travel as days; the server re-buckets the tree it already
    // holds, so editing them costs one in-memory pass and never a rescan.
    apiFetch(API + '/scans/' + encodeURIComponent(S.scanId) + '/ages?bounds=' + key, { timeout: 45000 }).then(function (r) {
      if (gen !== S.gen || key !== S.ageBounds.join(',')) return;
      var total = 0, max = 1;
      var list = r.buckets || [];
      list.forEach(function (b) { total += b.bytes; if (b.bytes > max) max = b.bytes; });
      S.dockData.ages = { list: list, total: total, max: max, key: key, echo: r.bounds || '' };
      S.core = list.length === 5 ? list : [];
      renderCore();
      if (summaryOnly) $('core-sample').classList.add('grow-in');
      if (!summaryOnly || S.dockTab === 'ages') renderAges();
    }).catch(function (e) {
      if (gen !== S.gen || key !== S.ageBounds.join(',')) return;
      $('age-state').textContent = e.message; $('age-state').hidden = false; });
  }

  function renderAges() {
    var d = S.dockData.ages;
    if (!d) return;
    var body = $('age-body');
    body.textContent = '';
    $('age-state').hidden = d.list.length > 0;
    var frag = document.createDocumentFragment();
    var max = 1;
    d.list.forEach(function (b) { if (b.bytes > max) max = b.bytes; });
    d.list.forEach(function (b, i) {
      var tr = document.createElement('tr');
      if (i % 2) tr.className = 'alt';
      var ageName = d.echo && d.list.length === S.ageBounds.length + 1 ? ageLabels()[i] : b.bucket;
      var ageTd = el('td', null, ageName);
      ageTd.title = ageName;
      tr.appendChild(ageTd);
      tr.appendChild(el('td', 'num', fmtBytes(b.bytes)));
      var bc = el('td', 'barcell');
      bc.appendChild(barEl(d.total ? b.bytes / d.total : 0));
      tr.appendChild(bc);
      tr.appendChild(el('td', 'num', fmtInt(b.files)));
      frag.appendChild(tr);
    });
    body.appendChild(frag);
    var custom = !!d.echo;
    setDockMeta(xlatef('ages-meta', [fmtBytes(d.total), fmtInt(d.list.length)],
        fmtBytes(d.total) + ' across ' + fmtInt(d.list.length) + ' age buckets'),
      custom
        ? xlatef('ages-meta-title-custom', [d.key.replace(/,/g, ' / ')],
          'Files grouped by last-write time on your cut points (' + d.key.replace(/,/g, ' / ') + ' days). Sizes are logical bytes; nothing was rescanned.')
        : xlate('ages-meta-title-fixed', 'Files grouped by last-write time. Sizes are logical bytes; nothing was rescanned.'), 'ages');
    $('age-hint').textContent = agePreview();
    $('age-hint').title = custom
      ? xlate('ages-hint-custom', 'The server re-bucketed the finished scan on these cut points.')
      : xlate('ages-hint-fixed', 'This server ignored the cut points; showing its fixed buckets.');
  }

  function loadTop() {
    if (S.dockData.top) { renderTop(); return; }
    var gen = S.gen;
    apiFetch(API + '/scans/' + encodeURIComponent(S.scanId) + '/top?limit=200', { timeout: 45000 }).then(function (r) {
      if (gen !== S.gen) return;
      var list = r.files || [];
      var max = 1;
      list.forEach(function (f) { if (f.size > max) max = f.size; });
      S.dockData.top = { list: list, max: max };
      renderTop();
    }).catch(function (e) { $('top-state').textContent = e.message; $('top-state').hidden = false; });
  }

  function renderTop() {
    var d = S.dockData.top;
    if (!d) return;
    var body = $('top-body');
    body.textContent = '';
    $('top-state').hidden = d.list.length > 0;
    var frag = document.createDocumentFragment();
    d.list.forEach(function (f, i) {
      var tr = document.createElement('tr');
      if (i % 2) tr.className = 'alt';
      tr.appendChild(el('td', 'num', String(i + 1)));
      var td = el('td', 'path clickable', f.path);
      td.title = xlatef('path-copy-title', [f.path], f.path + ' — click to copy');
      td.dataset.path = f.path;
      tr.appendChild(td);
      tr.appendChild(el('td', 'num', fmtBytes(f.size)));
      var bc = el('td', 'barcell');
      bc.appendChild(barEl(d.max ? f.size / d.max : 0));
      tr.appendChild(bc);
      tr.appendChild(el('td', null, fmtDate(f.mtime)));
      frag.appendChild(tr);
    });
    body.appendChild(frag);
    setDockMeta(xlatef('top-meta', [fmtInt(d.list.length)], fmtInt(d.list.length) + ' largest files'),
      xlate('top-meta-title', 'The largest individual files in the scan'), 'top');
  }

  function barEl(frac) {
    var b = el('span', 'bar');
    var i = el('i');
    layout(i).width = clamp(frac * 100, 0, 100).toFixed(2) + '%';
    layout(i).setProperty('--s', clamp(frac * 100, 0, 100).toFixed(0));
    b.appendChild(i);
    return b;
  }

  function findDuplicates() {
    if (!S.ready) { toast(xlate('toast-scan-first', 'Scan something first'), 'bad'); return; }
    var mib = parseFloat($('dup-min').value) || 1;
    var min = Math.max(1, Math.floor(mib * 1024 * 1024));
    $('dup-state').hidden = false;
    $('dup-state').textContent = xlate('dup-hashing', 'Hashing candidate files…');
    $('dup-body').textContent = '';
    $('dup-summary').textContent = '';
    var gen = S.gen;
    apiFetch(API + '/scans/' + encodeURIComponent(S.scanId) + '/dupes?min_size=' + min + '&limit=100', { timeout: 300000 })
      .then(function (r) {
        if (gen !== S.gen) return;
        var groups = r.groups || [];
        $('dup-state').hidden = groups.length > 0;
        if (!groups.length) $('dup-state').textContent = xlate('dup-no-groups', 'No duplicate groups at this threshold.');
        $('dup-summary').textContent = groups.length
          ? xlatef('dup-summary', [fmtInt(groups.length), fmtBytes(r.total_wasted)],
            fmtInt(groups.length) + ' groups · ' + fmtBytes(r.total_wasted) + ' reclaimable')
          : '';
        var maxWaste = 1;
        groups.forEach(function (g) { if (g.wasted > maxWaste) maxWaste = g.wasted; });
        var body = $('dup-body');
        body.textContent = '';
        var frag = document.createDocumentFragment();
        groups.forEach(function (g) {
          var tr = document.createElement('tr');
          tr.className = 'grp';
          tr.appendChild(el('td', 'name', fmtBytes(g.size) + ' × ' + g.count));
          tr.appendChild(el('td', 'num', fmtBytes(g.size * g.count)));
          var bc = el('td', 'barcell');
          bc.appendChild(barEl(g.wasted / maxWaste));
          tr.appendChild(bc);
          tr.appendChild(el('td', 'num', xlatef('dup-wasted', [fmtBytes(g.wasted)], fmtBytes(g.wasted) + ' wasted')));
          frag.appendChild(tr);
          var files = g.files || [];
          files.slice(0, 5).forEach(function (f) {
            var cr = document.createElement('tr');
            cr.className = 'child';
            var td = el('td', 'path clickable', f.path);
            td.title = xlatef('path-copy-title', [f.path], f.path + ' — click to copy');
            td.dataset.path = f.path;
            cr.appendChild(td);
            cr.appendChild(el('td', 'num', fmtBytes(f.size)));
            cr.appendChild(el('td', 'barcell', ''));
            cr.appendChild(el('td', 'num', fmtDate(f.mtime)));
            frag.appendChild(cr);
          });
          if (files.length > 5) {
            var more = document.createElement('tr');
            more.className = 'child';
            more.appendChild(el('td', 'path', xlatef('dup-more-copies', [fmtInt(files.length - 5)],
              '… ' + fmtInt(files.length - 5) + ' more copies')));
            more.appendChild(el('td', 'num', ''));
            more.appendChild(el('td', 'barcell', ''));
            more.appendChild(el('td', 'num', ''));
            frag.appendChild(more);
          }
        });
        body.appendChild(frag);
        setDockMeta(groups.length ? xlatef('dup-meta', [fmtBytes(r.total_wasted)], fmtBytes(r.total_wasted) + ' reclaimable') : '',
          groups.length ? xlate('dup-meta-title', 'Space reclaimable by keeping one copy of each duplicate group')
            : xlate('dup-meta-none', 'No duplicate groups at this threshold'));
      }).catch(function (e) {
        if (gen !== S.gen) return;
        $('dup-state').hidden = false;
        $('dup-state').textContent = e.message;
      });
  }

  function loadSnapshots() {
    return apiGet('/snapshots').then(function (r) {
      var snaps = r.snapshots || [];
      S.dockData.snaps = snaps;
      S.dockData.snapsError = '';
      S.dockData.snapsLoaded = true;
      ['diff-a', 'diff-b'].forEach(function (id) {
        var sel = $(id);
        if (!sel) return;
        var keep = sel.value;
        sel.textContent = '';
        if (!snaps.length) {
          var o = document.createElement('option');
          o.value = '';
          o.textContent = xlate('diff-no-snapshot-option', 'no snapshots yet');
          sel.appendChild(o);
          return;
        }
        snaps.forEach(function (s) {
          var o = document.createElement('option');
          o.value = s.path;
          o.textContent = s.name + ' · ' + fmtDate(s.mtime) + ' · ' + fmtBytes(s.size);
          sel.appendChild(o);
        });
        if (keep) sel.value = keep;
      });
      if (snaps.length >= 2) {
        $('diff-a').value = snaps[snaps.length - 2].path;
        $('diff-b').value = snaps[snaps.length - 1].path;
      }
      return snaps;
    }).catch(function (e) {
      // A failed request is not the same thing as an empty snapshot list: keep
      // the error so the pane can show it (with Retry) and never the
      // "No snapshots yet" copy.
      S.dockData.snaps = [];
      S.dockData.snapsLoaded = false;
      S.dockData.snapsError = friendlyError(e);
      ['diff-a', 'diff-b'].forEach(function (id) {
        var sel = $(id);
        if (sel) sel.textContent = '';
      });
      return [];
    });
  }

  function renderDiffState() {
    var state = $('diff-state');
    if (!state) return;
    var old = $('diff-retry');
    if (old && old.parentNode) old.parentNode.removeChild(old);
    if (S.dockData.snapsError) {
      state.hidden = false;
      state.textContent = xlatef('diff-load-failed', [S.dockData.snapsError], 'Could not load snapshots — {0}');
      var retry = el('button', 'btn ghost small', xlate('diff-retry', 'Retry'));
      retry.type = 'button';
      retry.id = 'diff-retry';
      layout(retry).marginLeft = 'var(--space-2)';
      retry.addEventListener('click', function () { loadSnapshots().then(renderDiffState); });
      state.appendChild(document.createTextNode(' '));
      state.appendChild(retry);
      return;
    }
    var snaps = S.dockData.snaps || [];
    if (!snaps.length) {
      if (!S.dockData.snapsLoaded) { state.hidden = true; state.textContent = ''; return; }
      state.hidden = false;
      state.textContent = xlate('diff-no-snapshots', 'No snapshots yet. Use “Snapshot now” to record this scan, then scan again later and compare.');
    } else {
      state.hidden = true;
      state.textContent = '';
    }
  }

  // ------------------------------------------------- history / schedules panel
  // Read-only views over GET /api/v1/schedules and GET /api/v1/history (UX
  // review P1-6). Each list keeps its own loading / empty / error state; a
  // failed fetch shows the error copy and a Retry button, never the empty text.
  function hsCadenceText(plan) {
    var every = plan ? Number(plan.every !== undefined ? plan.every : plan.every_minutes) : 0;
    if (every > 0) return xlatef('hs-cadence-every', [fmtInt(every)], 'every {0} min');
    if (plan && plan.weekly) {
      return xlatef('hs-cadence-weekly', [plan.day || 'SUN', plan.time || ''],
        'weekly on {0} at {1}');
    }
    return xlatef('hs-cadence-daily', [plan && plan.time ? plan.time : ''], 'daily at {0}');
  }

  function hsSetState(section, text, retryId, retryFn) {
    var state = $(section === 'sched' ? 'hs-sched-state' : 'hs-hist-state');
    if (!state) return;
    state.textContent = '';
    if (!text) { state.hidden = true; return; }
    state.hidden = false;
    state.appendChild(document.createTextNode(text));
    if (retryId && retryFn) {
      var btn = el('button', 'btn ghost small hs-retry', xlate('retry', 'Retry'));
      btn.type = 'button';
      btn.id = retryId;
      btn.addEventListener('click', retryFn);
      state.appendChild(document.createTextNode(' '));
      state.appendChild(btn);
    }
  }

  function renderSchedules() {
    var body = $('hs-sched-body');
    if (!body) return;
    body.textContent = '';
    var st = S.hs.sched;
    if (st.error) {
      hsSetState('sched',
        xlatef('hs-schedules-error', [st.error], 'Could not load schedules — {0}'),
        'hs-sched-retry', function () { loadHistoryPanel(true); });
      return;
    }
    if (!st.loaded) {
      hsSetState('sched', xlate('hs-loading', 'Loading…'));
      return;
    }
    var list = st.list || [];
    if (!list.length) {
      hsSetState('sched', xlate('hs-schedules-empty',
        'No schedules yet — create one with `volundex schedule`'));
      return;
    }
    hsSetState('sched', '');
    var frag = document.createDocumentFragment();
    list.forEach(function (p) {
      var tr = document.createElement('tr');
      var name = el('td', 'hs-name', p.name || '—');
      name.title = p.plan_file || p.name || '';
      tr.appendChild(name);
      var path = el('td', 'path', p.path || '—');
      path.title = p.path || '';
      tr.appendChild(path);
      tr.appendChild(el('td', 'hs-cadence', hsCadenceText(p)));
      frag.appendChild(tr);
    });
    body.appendChild(frag);
  }

  function renderHistoryLog() {
    var body = $('hs-hist-body');
    var meta = $('hs-hist-meta');
    if (!body) return;
    body.textContent = '';
    if (meta) meta.textContent = '';
    var st = S.hs.hist;
    if (st.error) {
      hsSetState('hist',
        xlatef('hs-history-error', [st.error], 'Could not load history — {0}'),
        'hs-hist-retry', function () { loadHistoryPanel(true); });
      return;
    }
    if (!st.loaded) {
      hsSetState('hist', xlate('hs-loading', 'Loading…'));
      return;
    }
    var list = st.list || [];
    if (!list.length) {
      hsSetState('hist', xlate('hs-history-empty', 'No history yet — run a scan'));
      return;
    }
    hsSetState('hist', '');
    if (meta) meta.textContent = fmtInt(list.length);
    var frag = document.createDocumentFragment();
    list.forEach(function (e) {
      var tr = document.createElement('tr');
      var ts = e.ts !== undefined ? e.ts : (e.time ? Math.floor(Date.parse(e.time) / 1000) : 0);
      var t = el('td', 'num hs-time', fmtDate(ts));
      t.title = fmtDateFull(ts);
      tr.appendChild(t);
      var p = el('td', 'path', e.path || '—');
      p.title = e.path || '';
      tr.appendChild(p);
      var sz = el('td', 'num', fmtBytes(e.bytes));
      if (e.bytes !== undefined)
        sz.title = xlatef('tip-size-bytes', [fmtInt(e.bytes)], '{0} bytes');
      tr.appendChild(sz);
      tr.appendChild(el('td', 'num', fmtInt(e.files)));
      frag.appendChild(tr);
    });
    body.appendChild(frag);
  }

  function loadSchedules(force) {
    var st = S.hs.sched;
    if (st.loading || (st.loaded && !force)) return Promise.resolve();
    st.loading = true;
    if (!st.loaded) st.error = '';
    renderSchedules();
    return apiGet('/schedules', { timeout: 10000 }).then(function (r) {
      st.list = (r && r.schedules) || [];
      st.error = '';
      st.loaded = true;
      st.loading = false;
      renderSchedules();
    }).catch(function (e) {
      st.loading = false;
      st.list = [];
      st.loaded = false;
      st.error = friendlyError(e);
      renderSchedules();
    });
  }

  function loadHistoryLog(force) {
    var st = S.hs.hist;
    if (st.loading || (st.loaded && !force)) return Promise.resolve();
    st.loading = true;
    if (!st.loaded) st.error = '';
    renderHistoryLog();
    return apiGet('/history?limit=500', { timeout: 10000 }).then(function (r) {
      st.list = (r && r.entries) || [];
      st.error = '';
      st.loaded = true;
      st.loading = false;
      renderHistoryLog();
    }).catch(function (e) {
      st.loading = false;
      st.list = [];
      st.loaded = false;
      st.error = friendlyError(e);
      renderHistoryLog();
    });
  }

  function loadHistoryPanel(force) {
    loadSchedules(!!force);
    loadHistoryLog(!!force);
  }

  function takeSnapshot() {
    if (!S.ready) { toast(xlate('toast-scan-first', 'Scan something first'), 'bad'); return; }
    apiSend('POST', '/scans/' + encodeURIComponent(S.scanId) + '/snapshot', {}).then(function (r) {
      toast(xlatef('toast-snapshot-saved', [r.path], 'Snapshot saved: {0}'), 'ok');
      loadSnapshots().then(renderDiffState);
    }).catch(function (e) { toast(e.message, 'bad'); });
  }

  function runDiff() {
    var a = $('diff-a').value, b = $('diff-b').value;
    if (!a || !b) { toast(xlate('toast-pick-two-snapshots', 'Pick two snapshots'), 'bad'); return; }
    $('diff-state').hidden = false;
    $('diff-state').textContent = xlate('diff-comparing', 'Comparing…');
    $('diff-body').textContent = '';
    var gen = S.gen;
    apiSend('POST', '/diff', { a_path: a, b_path: b }).then(function (r) {
      if (gen !== S.gen) return;
      $('diff-state').hidden = true;
      $('diff-summary').textContent = xlatef('diff-total', [(r.total_delta >= 0 ? '+' : '−') + fmtBytes(Math.abs(r.total_delta)),
        fmtBytes(r.from.total), fmtBytes(r.to.total)],
        'total ' + (r.total_delta >= 0 ? '+' : '−') + fmtBytes(Math.abs(r.total_delta)) +
        ' (' + fmtBytes(r.from.total) + ' → ' + fmtBytes(r.to.total) + ')');
      var groups = r.groups || [];
      var maxAbs = 1;
      groups.forEach(function (g) { maxAbs = Math.max(maxAbs, Math.abs(g.delta)); });
      var body = $('diff-body');
      var frag = document.createDocumentFragment();
      groups.forEach(function (g) {
        var tr = document.createElement('tr');
        if (g.kind === 'gone') tr.className = 'child';
        var dpath = el('td', 'path', g.path);
        var kind = xlate(['diff', g.kind].join('-'), g.kind);
        dpath.title = kind + ' · ' + g.path;
        tr.appendChild(dpath);
        tr.appendChild(el('td', 'num', fmtBytes(g.from)));
        tr.appendChild(el('td', 'num', fmtBytes(g.to)));
        var td = el('td', 'num delta ' + (g.delta === 0 ? 'flat' : g.delta > 0 ? 'up' : 'down'),
          g.delta === 0 ? kind : (g.delta > 0 ? '+' : '−') + fmtBytes(Math.abs(g.delta)));
        td.title = kind;
        tr.appendChild(td);
        frag.appendChild(tr);
      });
      body.appendChild(frag);
      setDockMeta(xlatef('diff-changed', [fmtInt(groups.length)], fmtInt(groups.length) + ' changed folders'),
        xlate('diff-changed-title', 'Folders whose size differs between the two snapshots'));
    }).catch(function (e) {
      if (gen !== S.gen) return;
      $('diff-state').hidden = false;
      $('diff-state').textContent = e.message;
    });
  }

  // ------------------------------------------------------------------ recent
  function loadRecent() {
    return apiFetch(API + '/scans', { timeout: 10000 }).then(function (r) {
      S.recent = (r.scans || []).slice().sort(function (a, b) {
        return (b.started_unix || 0) - (a.started_unix || 0);
      });
      restoreTabs();
      // Keep open tabs' state/path in step with the service without opening
      // new tabs: only the ones the user already has open are updated.
      var tabChanged = false;
      S.recent.forEach(function (s) {
        var t = s && findScanTab(s.id);
        if (!t) return;
        var before = t.path + '\u0001' + t.name + '\u0001' + t.state;
        upsertScanTab(s);
        // The list refresh can be the first place a fast scan is seen
        // as done/error/cancelled; only scans with an open tab announce.
        notifyScanTerminal(s);
        if (t.path + '\u0001' + t.name + '\u0001' + t.state !== before) tabChanged = true;
      });
      renderRecent();
      if (tabChanged) renderScanTabs();
      syncWelcomeShortcuts();
    }).catch(function () {});
  }

  function renderRecent() {
    var list = $('recent-list');
    if (!list) return;
    list.textContent = '';
    if (!S.recent.length) {
      list.appendChild(el('li', 'recent-item', xlate('recent-empty', 'No scans in memory yet.')));
      return;
    }
    S.recent.forEach(function (s) {
      var li = el('li', 'recent-item');
      li.setAttribute('role', 'button');
      li.tabIndex = 0;
      li.title = xlatef('recent-open-title', [s.path], s.path + ' — open this scan');
      if (s.id === S.scanId) li.setAttribute('aria-current', 'true');
      var dot = el('span', 'recent-dot ' + (s.state === 'done' ? 'done' : s.state === 'running' ? 'running' : s.state === 'error' ? 'error' : ''));
      var body = el('div');
      var rp = el('div', 'recent-path', s.path);
      rp.title = s.path;
      body.appendChild(rp);
      body.appendChild(el('div', 'recent-meta', xlatef('recent-meta', [fmtBytes(s.bytes), fmtInt(s.files), engineName(s.engine_used || s.engine_requested)],
        fmtBytes(s.bytes) + ' · ' + fmtInt(s.files) + ' files · ' + engineName(s.engine_used || s.engine_requested))));
      li.appendChild(dot);
      li.appendChild(body);
      var stateTxt = scanListStateText(s.state);
      li.appendChild(el('span', 'recent-meta', (stateTxt || s.state || '') + (s.elapsed_s ? ' · ' + fmtDur(s.elapsed_s) : '')));
      li.addEventListener('click', function () { showRecent(false); openScan(s.id, s); });
      li.addEventListener('keydown', function (ev) {
        if (ev.key === 'Enter' || ev.key === ' ') { ev.preventDefault(); showRecent(false); openScan(s.id, s); }
      });
      list.appendChild(li);
    });
  }

  function showRecent(on) {
    var pop = $('recent-pop'), btn = $('recent-btn');
    if (!pop) return;
    pop.hidden = !on;
    if (btn) btn.setAttribute('aria-expanded', on ? 'true' : 'false');
    if (on) loadRecent().then(function () { var f = pop.querySelector('.recent-item'); if (f) f.focus(); });
  }

  // ---------------------------------------------------------------- welcome
  function showWelcome(on) {
    var w = $('empty');
    if (!w) return;
    w.hidden = !on;
    // Before there is a scan the other panes have nothing to say.
    document.querySelector('.app').classList.toggle('is-start', !!on && !S.scanId);
    if (on && !S.scanId) {
      $('empty-title').textContent = xlate('welcome-title', 'See what fills your disk.');
      $('empty-body').textContent = xlate('welcome-body', 'Choose a drive, or type a folder above. Volundex only reads: it never deletes, moves or sends anything.');
    }
  }

  function updateEmptyTips() {
    var ul = $('empty-tips');
    if (!ul) return;
    ul.textContent = '';
    (S.signIn ? [
      xlate('tip-token-copy', 'The terminal where you started `volundex serve` shows the access token.'),
      xlate('tip-token-fresh', 'Every start makes a new token, unless you chose your own.')
    ] : [
      xlate('tip-mft', 'Run Volundex as administrator to read a whole drive in seconds, protected folders included.')
    ]).forEach(function (t) { ul.appendChild(el('li', null, t)); });
  }

  // ------------------------------------------------- welcome shortcuts + reset
  // The chips are one click to a running scan. The server does not expose the
  // user's home folder, so the Home chip only appears when a finished scan of
  // a C:\Users\<name> path makes it known; the Last scan chip uses the path
  // persisted from this browser's previous scan. The Reopen button opens the
  // most recent scan still held in the service's memory.
  function syncWelcomeShortcuts() {
    var last = $('chip-last');
    var lastPath = storeGet('volundex.lastPath', '');
    if (last && lastPath && !S.scanId) {
      last.dataset.path = lastPath;
      last.textContent = lastPath.length > 26 ? '…' + lastPath.slice(-25) : lastPath;
      last.title = xlatef('tip-chip-scan', [lastPath], 'One click — scan {0}');
      last.hidden = false;
    }
    var home = $('chip-home');
    if (home) {
      var found = S.home || '';
      for (var i = 0; !found && i < (S.recent || []).length; i++) {
        var p = String((S.recent[i] || {}).path || '');
        if (/^[A-Za-z]:\\Users\\[^\\]+$/.test(p)) { found = p; break; }
      }
      if (found && !S.scanId) {
        home.dataset.path = found;
        home.textContent = xlate('chip-home', 'Home') + ' — ' + found.split('\\').pop();
        home.title = xlatef('tip-chip-scan', [found], 'One click — scan {0}');
        home.hidden = false;
      }
    }
    var resume = $('empty-resume');
    if (resume) {
      var s0 = (S.recent || []).find(function (s) { return s && s.id; });
      if (s0 && !S.scanId) {
        var labelTxt = xlate('reopen-last', 'Reopen last scan');
        var pathTxt = s0.path || s0.id;
        var resumeState = s0.state && s0.state !== 'done'
          ? ' (' + scanListStateText(s0.state) + ')' : '';
        var rLabel = resume.querySelector('.resume-label');
        var rPath = resume.querySelector('.resume-path');
        var rState = resume.querySelector('.resume-state');
        if (rLabel && rPath && rState) {
          rLabel.textContent = labelTxt;
          rPath.textContent = '';
          // Long paths offer a line break after every separator (the CSS
          // sibling lets .resume-path ellipsize or wrap) so the button never
          // forces the welcome pane wider than its viewport.
          var parts = String(pathTxt).split(/([\\/])/);
          for (var pi = 0; pi < parts.length; pi++) {
            if (!parts[pi]) continue;
            rPath.appendChild(document.createTextNode(parts[pi]));
            if (parts[pi] === '\\' || parts[pi] === '/') rPath.appendChild(document.createElement('wbr'));
          }
          rState.textContent = resumeState;
          resume.title = labelTxt + ' — ' + pathTxt + resumeState;
        } else {
          resume.textContent = labelTxt + ' — ' + pathTxt + resumeState;
        }
        resume.hidden = false;
        resume.dataset.scanId = s0.id;
      } else {
        resume.hidden = true;
      }
    }
  }

  // Put the user-owned layout back to the defaults the CSS and scripts ship
  // with: pane widths, inspector/dock heights, column widths and visibility.
  // Preferences about data (theme, complexity, search history, filters) stay.
  function resetView() {
    askConfirm(xlate('confirm-reset-view', 'Reset the panes, dock and table columns to their default layout?'),
      xlate('confirm-reset-yes', 'Reset'), xlate('confirm-cancel', 'Cancel'), resetViewNow);
  }

  function resetViewNow() {
    ['volundex.cols', 'volundex.left', 'volundex.right', 'volundex.insp', 'volundex.dock',
     'volundex.dockCollapsed', 'volundex.paneLeft', 'volundex.paneRight', COL_KEY
    ].forEach(function (k) {
      try { localStorage.removeItem(k); } catch (e) {}
    });
    savePrefsLater();
    S.colW = {};
    S.colVis = {};
    paneLeftPref = null;
    paneRightPref = null;
    dockPref = '';
    applyCols();
    buildTableHead();
    buildColList();
    layout(document.documentElement).setProperty('--insp-h', '216px');
    layout(document.documentElement).setProperty('--dock-h', '150px');
    layout($('split')).setProperty('--w-left', '302px');
    layout($('split')).setProperty('--w-right', defaultRightWidth() + 'px');
    setDockCollapsed(false, false);
    applyPaneDefaults();
    applyDockDefault();
    scheduleTreemap();
    toast(xlate('toast-view-reset', 'View reset — panes, columns and dock back to defaults'), 'ok');
  }

  // ------------------------------------------------------------ help / about
  var helpReturnFocus = null;
  function showHelp(on) {
    var back = $('help-modal');
    if (!back) return;
    back.hidden = !on;
    // Everything except the dialog is inert while it is open: mouse, Tab and
    // the screen reader's virtual cursor stay inside the modal.
    var bodyKids = document.body.children;
    for (var bi = 0; bi < bodyKids.length; bi++) {
      var kid = bodyKids[bi];
      if (kid !== back && kid.tagName !== 'SCRIPT' && kid.tagName !== 'NOSCRIPT') kid.inert = !!on;
    }
    var btn = $('help-btn');
    if (on) {
      helpReturnFocus = document.activeElement;
      var close = $('help-close');
      if (close) close.focus();
      fillHelpMeta(S.meta);
    } else if (helpReturnFocus && helpReturnFocus !== document.body && helpReturnFocus.focus) {
      try { helpReturnFocus.focus(); } catch (e) { if (btn) btn.focus(); }
      helpReturnFocus = null;
    } else if (btn) {
      btn.focus();
    }
  }
  function fillHelpMeta(m) {
    var ver = $('help-ver'), meta = $('help-meta');
    if (!ver || !meta) return;
    if (!m) { meta.textContent = xlate('help-reading', ' — reading the local service…'); return; }
    ver.textContent = 'Volundex v' + (m.version || '?');
    var scansN = fmtInt(m.scans || 0);
    meta.textContent = xlatef('help-meta', [m.host || xlate('this-machine', 'this machine'), m.os || 'windows',
      xlatef((m.scans || 0) === 1 ? 'help-scans-one' : 'help-scans-many', [scansN],
        scansN + ((m.scans || 0) === 1 ? ' scan' : ' scans'))],
      ' — on ' + (m.host || 'this machine') + ' (' + (m.os || 'windows') + '), ' +
      scansN + ((m.scans || 0) === 1 ? ' scan' : ' scans') + ' in memory');
  }

  // ------------------------------------------------------------- split/dock
  function readPx(name, def) {
    var v = parseInt(storeGet(name, ''), 10);
    return isNaN(v) ? def : v;
  }

  // The map takes 37% of a wide window, but not the room the table needs for
  // all its columns (1050 px with the folder pane, the gaps and the margins),
  // and never more than half of a narrow one.
  function defaultRightWidth() {
    var w = window.innerWidth || 1280;
    return Math.round(Math.min(w * 0.5, 680, Math.max(390, Math.min(w * 0.37, w - 1050))));
  }

  // Under 1100 px the folder pane and the analysis pane become optional: there
  // is only room for the table plus at most one side pane. The buttons in the
  // Contents header stay visible and flip these classes. The CSS owner may
  // expose the same buttons at wider sizes too; when they are visible the
  // choice is honoured there as well and remembered in localStorage.
  function paneTogglesVisible() {
    var b = $('pane-left-toggle') || $('pane-right-toggle');
    if (!b) return false;
    var cs = window.getComputedStyle ? window.getComputedStyle(b) : null;
    return !!cs && cs.display !== 'none' && cs.visibility !== 'hidden';
  }

  function persistPane(which) {
    var pref = which === 'left' ? paneLeftPref : paneRightPref;
    if (pref === null || pref === undefined) return;
    storeSet('volundex.pane' + (which === 'left' ? 'Left' : 'Right'), pref ? '1' : '0');
  }

  function setPaneOpen(which, open) {
    var split = $('split');
    if (!split) return;
    var narrow = window.innerWidth < 1100;
    if (narrow && open) {
      var other = which === 'left' ? 'right' : 'left';
      split.classList.add('no-' + other);
      if (other === 'left') { paneLeftOpen = false; paneLeftPref = false; }
      else { paneRightOpen = false; paneRightPref = false; }
      var ob = $('pane-' + other + '-toggle');
      if (ob) {
        ob.setAttribute('aria-expanded', 'false');
        ob.setAttribute('aria-pressed', 'false');
      }
      persistPane(other);
    }
    split.classList.toggle('no-' + which, !open);
    if (which === 'left') { paneLeftOpen = open; paneLeftPref = open; }
    else { paneRightOpen = open; paneRightPref = open; }
    var btn = $('pane-' + which + '-toggle');
    if (btn) {
      btn.setAttribute('aria-expanded', open ? 'true' : 'false');
      btn.setAttribute('aria-pressed', open ? 'true' : 'false');
    }
    persistPane(which);
    applyCols();
    scheduleTreemap();
  }

  function applyPaneDefaults() {
    var split = $('split');
    if (!split) return;
    var narrow = window.innerWidth < 1100;
    if (!narrow && !paneTogglesVisible()) {
      split.classList.remove('no-left', 'no-right');
      paneLeftOpen = true;
      paneRightOpen = true;
      var lb = $('pane-left-toggle'), rb = $('pane-right-toggle');
      if (lb) { lb.setAttribute('aria-expanded', 'true'); lb.setAttribute('aria-pressed', 'true'); }
      if (rb) { rb.setAttribute('aria-expanded', 'true'); rb.setAttribute('aria-pressed', 'true'); }
      return;
    }
    // Wide defaults to both panes open. Below 1100 px only one side pane fits,
    // and it must be the TREEMAP (right pane): this is a disk-space analyser,
    // and the earlier rule closed both panes below 900 px, so a first-run user
    // at 768 px saw a bare table with no map at all (observed in a browser).
    // The first attempt at this fix opened the LEFT pane, which is the folder
    // list - measured, and wrong. A stored user choice still wins.
    var lo = paneLeftPref === null ? !narrow : paneLeftPref;
    var ro = paneRightPref === null ? true : paneRightPref;
    if (narrow && lo && ro) { lo = false; }            // one side pane at a time: keep the treemap
    if (narrow && !lo && !ro) { ro = true; }           // never hide both: show the map
    paneLeftOpen = lo;
    paneRightOpen = ro;
    split.classList.toggle('no-left', !lo);
    split.classList.toggle('no-right', !ro);
    var lb2 = $('pane-left-toggle'), rb2 = $('pane-right-toggle');
    if (lb2) { lb2.setAttribute('aria-expanded', lo ? 'true' : 'false'); lb2.setAttribute('aria-pressed', lo ? 'true' : 'false'); }
    if (rb2) { rb2.setAttribute('aria-expanded', ro ? 'true' : 'false'); rb2.setAttribute('aria-pressed', ro ? 'true' : 'false'); }
  }

  function togglePane(which) {
    var split = $('split');
    var open = !split.classList.contains('no-' + which);
    setPaneOpen(which, !open);
  }

  // The dock is an analysis extra, not the main table: below 700 px of height
  // it starts collapsed, and in every case CSS caps the open dock at 30vh.
  function setDockCollapsed(collapsed, user) {
    var dock = $('dock'), btn = $('dock-toggle');
    if (!dock) return;
    dock.classList.toggle('collapsed', collapsed);
    if (btn) {
      btn.textContent = collapsed ? xlate('dock-show', 'Show') : xlate('dock-hide', 'Hide');
      btn.setAttribute('aria-expanded', collapsed ? 'false' : 'true');
      btn.title = collapsed ? xlate('dock-show-title', 'Show the analysis dock') : xlate('dock-hide-title', 'Collapse the dock');
    }
    if (user) {
      dockPref = collapsed ? '1' : '0';
      storeSet('volundex.dockCollapsed', dockPref);
    }
    scheduleTreemap();
  }

  function applyDockDefault() {
    if (dockPref !== '') { setDockCollapsed(dockPref === '1', false); return; }
    setDockCollapsed(window.innerHeight < 700, false);
  }

  function paneShown(which) {
    var split = $('split');
    return !!split && !split.classList.contains('no-' + which);
  }

  // `quiet`: fitting the window, which is nobody's choice and is not remembered.
  function setLeft(px, quiet) {
    var split = $('split');
    if (!split) return;
    var max = split.clientWidth - (paneShown('right') ? getRight() : 0) - 250;
    px = clamp(px, 180, Math.max(180, Math.min(760, max)));
    layout(split).setProperty('--w-left', Math.round(px) + 'px');
    var g = $('gutter-l');
    if (g) g.setAttribute('aria-valuenow', String(Math.round(px)));
    if (!quiet) storeLater('volundex.left', Math.round(px));
    applyCols();
  }

  function setRight(px, quiet) {
    var split = $('split');
    if (!split) return;
    var max = split.clientWidth - (paneShown('left') ? getLeft() : 0) - 250;
    px = clamp(px, 300, Math.max(300, Math.min(820, max)));
    layout(split).setProperty('--w-right', Math.round(px) + 'px');
    var g = $('gutter-r');
    if (g) g.setAttribute('aria-valuenow', String(Math.round(px)));
    if (!quiet) storeLater('volundex.right', Math.round(px));
    scheduleTreemap();
  }

  function getLeft() {
    return parseInt(getComputedStyle($('split')).getPropertyValue('--w-left'), 10) || 302;
  }
  function getRight() {
    return parseInt(getComputedStyle($('split')).getPropertyValue('--w-right'), 10) || 442;
  }
  function getInspH() {
    return parseInt(getComputedStyle(document.documentElement).getPropertyValue('--insp-h'), 10) || 216;
  }
  function setInspH(px) {
    var pane = document.querySelector('.pane-right');
    var total = pane ? pane.clientHeight : 600;
    px = clamp(px, 140, Math.max(160, total - 150));
    layout(document.documentElement).setProperty('--insp-h', Math.round(px) + 'px');
    var g = $('gutter-rv');
    if (g) g.setAttribute('aria-valuenow', String(Math.round(px)));
    storeLater('volundex.insp', Math.round(px));
    scheduleTreemap();
  }
  function getDockH() {
    var v = parseInt(storeGet('volundex.dock', ''), 10);
    return isNaN(v) ? 150 : v;
  }
  function setDockH(px) {
    px = clamp(px, 90, Math.min(520, window.innerHeight - 220));
    layout(document.documentElement).setProperty('--dock-h', Math.round(px) + 'px');
    var g = $('dock-gutter');
    if (g) g.setAttribute('aria-valuenow', String(Math.round(px)));
    storeLater('volundex.dock', Math.round(px));
  }

  function wireGutter(node, axis, getter, setter, step, min, max) {
    if (!node) return;
    var dragging = false, start = 0, startVal = 0, sign = 1;

    node.addEventListener('pointerdown', function (ev) {
      dragging = true;
      start = axis === 'x' ? ev.clientX : ev.clientY;
      startVal = getter();
      sign = node.classList.contains('h') ? -1 : (node.id === 'gutter-r' ? -1 : 1);
      node.classList.add('dragging');
      try { node.setPointerCapture(ev.pointerId); } catch (e) {}
      layout(document.body).cursor = axis === 'x' ? 'col-resize' : 'row-resize';
      ev.preventDefault();
    });
    node.addEventListener('pointermove', function (ev) {
      if (!dragging) return;
      var d = (axis === 'x' ? ev.clientX : ev.clientY) - start;
      setter(startVal + sign * d);
    });
    function end() {
      if (!dragging) return;
      dragging = false;
      node.classList.remove('dragging');
      layout(document.body).cursor = '';
    }
    node.addEventListener('pointerup', end);
    node.addEventListener('pointercancel', end);
    node.addEventListener('lostpointercapture', end);

    node.addEventListener('keydown', function (ev) {
      var cur = getter();
      if (ev.key === 'ArrowLeft' || ev.key === 'ArrowUp') { ev.preventDefault(); setter(cur - step); }
      else if (ev.key === 'ArrowRight' || ev.key === 'ArrowDown') { ev.preventDefault(); setter(cur + step); }
      else if (ev.key === 'Home') { ev.preventDefault(); setter(min); }
      else if (ev.key === 'End') { ev.preventDefault(); setter(max); }
    });
  }

  // ------------------------------------------------------------------- theme
  function applyTheme(t) {
    document.documentElement.setAttribute('data-theme', t);
    storeSet('volundex.theme', t);
    var btn = $('theme-btn');
    if (btn) {
      btn.dataset.mode = t;
      xlateTitle(btn, t === 'auto' ? 'theme-tip-auto' : t === 'dark' ? 'theme-tip-dark' : 'theme-tip-light',
        'Theme: ' + (t === 'auto' ? 'follow the system' : t) + ' — click for ' +
        (t === 'auto' ? 'dark' : t === 'dark' ? 'light' : 'auto'));
      btn.setAttribute('aria-label', xlate(t === 'auto' ? 'theme-aria-auto' : t === 'dark' ? 'theme-aria-dark' : 'theme-aria-light', 'Colour theme'));
    }
    Array.prototype.forEach.call(document.querySelectorAll('[data-theme-set]'), function (b) {
      b.setAttribute('aria-pressed', b.dataset.themeSet === t ? 'true' : 'false');
    });
    var meta = document.querySelector('meta[name="theme-color"]');
    var light = t === 'light' || (t === 'auto' && window.matchMedia && window.matchMedia('(prefers-color-scheme: light)').matches);
    if (meta) meta.setAttribute('content', light ? '#ECE9F2' : '#120F1A');
    scheduleTreemap();
    // The legend swatches are painted from the theme tokens; repaint them.
    if (!$('tm-legend') || !$('tm-legend').hidden) renderTmLegend(true);
  }

  function applyDensity(d) {
    document.documentElement.setAttribute('data-density', d);
    storeSet('volundex.density', d);
    var btn = $('density-btn');
    var h = treeRowHeight();
    if (btn) {
      var dname = d === 'compact' ? xlate('density-compact', 'Compact') : xlate('density-comfortable', 'Comfortable');
      btn.textContent = dname;
      xlateTitlef(btn, d === 'compact' ? 'density-tip-compact' : 'density-tip-comfortable', [h],
        'Row density: ' + (d === 'compact' ? 'compact' : 'comfortable') + ' (' + h + ' px rows) — switch to ' +
        (d === 'compact' ? 'comfortable' : 'compact'));
      btn.setAttribute('aria-label', xlatef('density-aria', [dname]));
      btn.setAttribute('aria-pressed', d === 'compact' ? 'true' : 'false');
    }
    if (treeList) { treeList.setRowHeight(h); treeList.setItems(treeList.items); }
    if (tableList) { tableList.setRowHeight(h); tableList.setItems(tableList.items); }
    applyCols();
    scheduleTreemap();
  }

  // -------------------------------------------------------------- complexity
  // Simple hides every c-norm panel and the detail columns; Expert adds the
  // diagnostics block and the raw flag column. The level is one attribute on
  // <html>, so the panels are hidden by the stylesheet rather than by
  // rewriting their markup, and the table is rebuilt from visibleCols().
  function applyComplexity(level, save) {
    if (COMPLEXITY_ORDER.indexOf(level) < 0) level = 'normal';
    var changed = S.complexity !== level;
    S.complexity = level;
    document.documentElement.setAttribute('data-complexity', level);
    if (save !== false) storeSet(COMPLEXITY_KEY, level);

    var seg = $('cplx-seg');
    if (seg) {
      var btns = seg.querySelectorAll('.seg-btn');
      for (var i = 0; i < btns.length; i++) {
        var lv = btns[i].dataset.level;
        btns[i].setAttribute('aria-pressed', lv === level ? 'true' : 'false');
        btns[i].title = xlate(COMPLEXITY_NOTE_KEY[lv] || lv, COMPLEXITY_NOTE[lv] || lv);
      }
    }

    // Simple has no advanced panel, expand-by-rule bar or legend to leave open.
    if (level === 'simple') {
      var adv = $('advanced'), advBtn = $('adv-toggle');
      if (adv) adv.hidden = true;
      if (advBtn) advBtn.setAttribute('aria-expanded', 'false');
      var xb = $('expand-bar');
      if (xb) {
        xb.hidden = true;
        var xbb = $('tree-expand');
        if (xbb) xbb.setAttribute('aria-expanded', 'false');
      }
      setViewBar(null, false);
    }

    // Rebuild the table with the columns this level allows: applyCols() sees
    // the new signature, rebuilds the header and resets the row pool.
    S.colSig = '';
    if (tableList) {
      applyCols();
      renderTable();
    }
    renderInspector();
    updateDiag();
    scheduleTreemap();
    if (changed && save !== false) toast(xlatef('toast-interface', [xlate(COMPLEXITY_NOTE_KEY[level] || level, COMPLEXITY_NOTE[level] || level)]), 'ok');
  }

  // --------------------------------------------------- expert diagnostics
  // The API reports both the requested and the used engine, but not the
  // thread count or the process priority. Threads therefore show what this
  // page asked for (0 = every core, which the server then picks) and the
  // priority names the server's documented default instead of inventing a
  // number. Raw flags are the scan's own flag word for the selected item.
  function updateDiag() {
    var e = $('diag-engine');
    if (!e) return;
    var scan = S.scan || {};
    var cores = (typeof navigator !== 'undefined' && navigator.hardwareConcurrency) || 0;
    var req = scan.engine_requested || S.reqEngine || '';
    var used = scan.engine_used || '';
    if (!req && !used) setTxt(e, '—');
    else if (used && req && used !== req) setTxt(e, engineName(req) + ' → ' + engineName(used));
    else setTxt(e, engineName(used || req));
    xlateTitlef(e, 'diag-engine-title', [req || '?', used || '?'], 'engine_requested=' + (req || '?') + ' · engine_used=' + (used || '?'));

    var th = $('diag-threads');
    if (S.reqThreads > 0) setTxt(th, xlatef('diag-threads-req', [S.reqThreads, cores || '?'], '{0} of {1} cores'));
    else setTxt(th, cores ? xlatef('diag-threads-all', [cores], 'all {0} cores') : xlate('diag-threads-cores', 'all cores'));
    xlateTitlef(th, 'diag-threads-title', [cores || xlate('diag-threads-unknown', 'an unknown number of')],
      'Threads this page asked the server for (0 means every available core). ' +
      'navigator.hardwareConcurrency reports ' + (cores || 'an unknown number of') + ' logical processors.');

    var pr = $('diag-prio');
    setTxt(pr, xlate('diag-prio-normal', 'normal'));
    xlateTitle(pr, 'diag-prio-title',
      'volundex serve runs its scan threads at THREAD_PRIORITY_NORMAL unless the ' +
      'server was started with --priority. The HTTP API does not expose the live priority.');

    var f = $('diag-flags');
    var sel = S.rowSel || S.focus;
    if (!sel) { setTxt(f, '—'); f.title = xlate('status-nothing-selected', 'Nothing selected'); return; }
    setTxt(f, flagsHex(sel.flags || 0));
    var names = flagNames(sel);
    xlateTitlef(f, 'diag-flags-title', [flagsHex(sel.flags || 0), names.length ? names.join(', ') : xlate('insp-no-attrs', 'no attributes')],
      flagsHex(sel.flags || 0) + ' — ' + (names.length ? names.join(', ') : 'no attributes'));
  }

  // ---------------------------------------------------------- settings sheet
  function moreParts() {
    return {
      btn: $('more-btn'),
      menu: $('more-menu'),
      slot: $('more-slot'),
      close: $('more-close'),
      bar: document.querySelector('.topbar')
    };
  }
  function moreIsOpen() {
    var m = $('more-menu');
    if (!m) return false;
    return !!m.open || m.hasAttribute('open');
  }
  function syncMoreState(open) {
    var p = moreParts();
    if (p.btn) p.btn.setAttribute('aria-expanded', open ? 'true' : 'false');
    if (p.bar) p.bar.classList.toggle('more-open', !!open);
  }
  // Visible, enabled tab stops inside the open More dialog, in DOM order.
  function moreFocusables() {
    var p = moreParts();
    if (!p.menu) return [];
    var sel = 'button:not([disabled]), a[href], input:not([disabled]), ' +
      'select:not([disabled]), textarea:not([disabled]), [tabindex]:not([tabindex="-1"])';
    var nodes = p.menu.querySelectorAll(sel);
    var out = [];
    for (var i = 0; i < nodes.length; i++) {
      var n = nodes[i];
      if (n.hidden || n.disabled) continue;
      if (n.tabIndex !== undefined && n.tabIndex < 0) continue;
      if (n.closest && n.closest('[hidden]')) continue;
      if (n.getClientRects) { if (!n.getClientRects().length) continue; }
      else if (!(n.offsetWidth || n.offsetHeight)) continue;
      out.push(n);
    }
    return out;
  }
  function openMore() {
    var p = moreParts();
    if (!p.menu) return;
    if (typeof p.menu.showModal === 'function') {
      try { p.menu.showModal(); } catch (e) { p.menu.setAttribute('open', ''); }
    } else {
      p.menu.setAttribute('open', '');
    }
    syncMoreState(true);
    // Open on the first moved control rather than the close button, so the
    // first Tab through the sheet walks the controls in reading order.
    var first = p.slot.querySelector('button, select, input, a[href], [tabindex]:not([tabindex="-1"])') ||
      p.menu.querySelector('button, select, input, a[href], [tabindex]:not([tabindex="-1"])');
    if (first) { try { first.focus(); } catch (e2) {} }
  }
  function closeMore() {
    var p = moreParts();
    if (!p.menu) return;
    var had = moreIsOpen();
    if (typeof p.menu.close === 'function' && p.menu.open) {
      try { p.menu.close(); } catch (e) { p.menu.removeAttribute('open'); }
    } else {
      p.menu.removeAttribute('open');
    }
    syncMoreState(false);
    if (had && p.btn && !p.btn.hidden && document.activeElement !== p.btn) {
      try { p.btn.focus(); } catch (e3) {}
    }
  }
  function setupTopbarMore() {
    var p = moreParts();
    if (!p.btn || !p.menu || !p.slot) return;
    p.btn.addEventListener('click', function () {
      if (moreIsOpen()) closeMore(); else openMore();
    });
    if (p.close) p.close.addEventListener('click', function () { closeMore(); });
    p.menu.addEventListener('click', function (ev) {
      if (ev.target === p.menu) closeMore();   // backdrop click outside the panel
    });
    p.menu.addEventListener('cancel', function () { syncMoreState(false); });
    p.menu.addEventListener('close', function () { syncMoreState(false); });
    // Keep Tab / Shift+Tab cycling only through the dialog's visible
    // focusable controls. Native modal dialogs usually contain focus, but a
    // browser can drop one step to <body> from the last control, so the wrap
    // is done explicitly here instead of relying on the browser.
    p.menu.addEventListener('keydown', function (ev) {
      if (ev.key === 'Escape') { ev.preventDefault(); closeMore(); return; }
      if (ev.key !== 'Tab') return;
      var f = moreFocusables();
      if (!f.length) { ev.preventDefault(); return; }
      var first = f[0], last = f[f.length - 1];
      var active = document.activeElement;
      if (!p.menu.contains(active)) {
        ev.preventDefault();
        try { (ev.shiftKey ? last : first).focus(); } catch (eT) {}
        return;
      }
      if (ev.shiftKey) {
        if (active === first || active === p.menu) { ev.preventDefault(); try { last.focus(); } catch (eT2) {} }
      } else if (active === last) {
        ev.preventDefault();
        try { first.focus(); } catch (eT3) {}
      }
    });
    // Reset view opens its own prompt: close first so focus
    // returns to the bar, then let the control's own handler run.
    p.menu.addEventListener('click', function (ev) {
      var t = ev.target;
      if (t && t.closest && t.closest('#reset-view-btn')) closeMore();
    }, true);
    document.addEventListener('click', function (ev) {
      if (!moreIsOpen()) return;
      if (p.menu.contains(ev.target) || p.btn.contains(ev.target)) return;
      closeMore();
    });
  }

  // ------------------------------------------------------------------- wire
  function wireEvents() {
    setupTopbarMore();
    $('scan-form').addEventListener('submit', startScan);
    var langSel = $('lang-select');
    if (langSel) langSel.addEventListener('change', function () { setLocale(langSel.value); });
    var optSc = $('opt-shortcuts');
    if (optSc) optSc.addEventListener('change', function () { applyShortcuts(optSc.checked); });
    var pathInput = $('scan-path');
    if (pathInput) pathInput.addEventListener('input', function () {
      syncPathTitle(pathInput);
      setFieldError(pathInput, 'scan-path-err', '');
    });
    // Defensive live-region attributes: index.html may add them in parallel,
    // but the search count and the empty/filter state must always be
    // announced by assistive tech.
    ['find-hint', 'ct-empty'].forEach(function (liveId) {
      var liveNode = $(liveId);
      if (!liveNode) return;
      if (!liveNode.getAttribute('role')) liveNode.setAttribute('role', 'status');
      if (!liveNode.getAttribute('aria-live')) liveNode.setAttribute('aria-live', 'polite');
      if (!liveNode.getAttribute('aria-atomic')) liveNode.setAttribute('aria-atomic', 'true');
    });
    // Only reserve room for the find status while it actually has text; the
    // empty search field uses that width for its placeholder and query.
    var findHint = $('find-hint');
    if (findHint) {
      var findWrap = findHint.closest ? findHint.closest('.findwrap') : null;
      var syncFindHint = function () {
        if (findWrap) findWrap.classList.toggle('has-hint', !!findHint.textContent.trim());
      };
      syncFindHint();
      if (window.MutationObserver) {
        new MutationObserver(syncFindHint).observe(findHint, { childList: true, characterData: true, subtree: true });
      }
    }
    $('stop-btn').addEventListener('click', stopScan);
    $('adv-toggle').addEventListener('click', function () {
      var a = $('advanced');
      var open = a.hidden;
      a.hidden = !open;
      this.setAttribute('aria-expanded', open ? 'true' : 'false');
    });

    $('theme-btn').addEventListener('click', function () {
      var cur = document.documentElement.getAttribute('data-theme') || 'auto';
      applyTheme(cur === 'auto' ? 'dark' : cur === 'dark' ? 'light' : 'auto');
    });
    Array.prototype.forEach.call(document.querySelectorAll('[data-theme-set]'), function (b) {
      b.addEventListener('click', function () { applyTheme(b.dataset.themeSet); });
    });
    $('density-btn').addEventListener('click', function () {
      var cur = document.documentElement.getAttribute('data-density') || 'comfortable';
      applyDensity(cur === 'compact' ? 'comfortable' : 'compact');
    });

    // Complexity: Simple / Normal / Expert. Persisted, and every level keeps
    // the scan form and the treemap, so a scan can be started and read in any
    // of them.
    var cplx = $('cplx-seg');
    if (cplx) {
      Array.prototype.forEach.call(cplx.querySelectorAll('.seg-btn'), function (b) {
        b.addEventListener('click', function () { applyComplexity(b.dataset.level); });
      });
    }

    // treemap view mode: Blocks / Iso / Cushion / Pie
    TM_MODES.forEach(function (m) {
      var b = $('tm-mode-' + m);
      if (b) b.addEventListener('click', function () { applyTmMode(m); });
    });

    $('recent-btn').addEventListener('click', function (ev) {
      ev.stopPropagation();
      showRecent($('recent-pop').hidden);
    });
    $('recent-refresh').addEventListener('click', function (ev) { ev.stopPropagation(); loadRecent(); });
    document.addEventListener('click', function (ev) {
      var pop = $('recent-pop');
      if (pop && !pop.hidden &&
          !ev.target.closest('#recent-pop') && !ev.target.closest('#recent-btn')) {
        showRecent(false);
      }
      var fh = $('find-hist');
      if (fh && !fh.hidden &&
          !ev.target.closest('#find-hist') && !ev.target.closest('#find-hist-btn') &&
          !ev.target.closest('#find-q')) {
        setSearchPop(false);
      }
      // The highlight legend and the column chooser are reference panels: they
      // stay open while rows are clicked or scrolled, and close on Escape, on
      // their own button, or when the other one opens.
    });

    $('banner-dismiss').addEventListener('click', hideBanner);
    $('banner-retry').addEventListener('click', function () {
      hideBanner();
      if (S.scanId) openScan(S.scanId); else loadMeta();
    });
    $('signin').addEventListener('submit', signIn);
    $('empty-retry').addEventListener('click', function () { loadMeta(); loadRecent(); });

    Array.prototype.forEach.call(document.querySelectorAll('.chipbtn[data-path]'), function (b) {
      b.addEventListener('click', function () {
        $('scan-path').value = b.dataset.path;
        // One click starts the scan; the chip is a suggestion, not a draft.
        startScan();
      });
    });
    var resumeBtn = $('empty-resume');
    if (resumeBtn) resumeBtn.addEventListener('click', function () {
      if (resumeBtn.dataset.scanId) openScan(resumeBtn.dataset.scanId);
    });

    $('reset-view-btn').addEventListener('click', resetView);
    $('help-btn').addEventListener('click', function () { showHelp(true); });
    $('help-close').addEventListener('click', function () { showHelp(false); });
    // A modal is a modal: Tab stays inside the dialog, click-away closes it.
    var helpBack = $('help-modal');
    helpBack.addEventListener('click', function (ev) {
      if (ev.target === helpBack) showHelp(false);
    });
    helpBack.addEventListener('keydown', function (ev) {
      if (ev.key !== 'Tab') return;
      var focusables = helpBack.querySelectorAll('button, a[href], input, select, textarea, [tabindex]:not([tabindex="-1"])');
      if (!focusables.length) return;
      var first = focusables[0], last = focusables[focusables.length - 1];
      if (!helpBack.contains(document.activeElement)) { ev.preventDefault(); first.focus(); return; }
      if (ev.shiftKey && ev.target === first) { ev.preventDefault(); last.focus(); }
      else if (!ev.shiftKey && ev.target === last) { ev.preventDefault(); first.focus(); }
    });

    $('tree-collapse').addEventListener('click', collapseAll);
    $('tm-up').addEventListener('click', tmUp);
    $('insp-up').addEventListener('click', goUp);
    $('insp-open').addEventListener('click', function () {
      var n = S.rowSel || S.focus;
      if (n && n.is_dir) focusNode(n, { expand: true, reveal: true });
    });
    $('copy-path').addEventListener('click', function () {
      var n = S.rowSel || S.focus;
      if (n) copyText(n.path || pathOfNode(n), xlate('copy-path-done', 'Copied path to clipboard'));
    });

    // clipboard: the button copies the view, Ctrl+C copies the selection
    var copyBtn = $('ct-copy');
    if (copyBtn) copyBtn.addEventListener('click', copyView);

    // tree
    var tree = $('tree-grid');
    tree.addEventListener('keydown', treeKey);
    tree.addEventListener('click', function (ev) {
      var row = ev.target.closest('.trow');
      if (!row) return;
      var id = parseInt(row.dataset.id, 10);
      var node = S.byId[id];
      if (!node) return;
      if (ev.target.closest('.twist')) {
        if (node.is_dir) toggleExpand(id);
        tree.focus({ preventScroll: true });
        ev.stopPropagation();
        return;
      }
      if (ev.detail === 2) {
        selectTreeNode(id, { immediate: true });
        focusNode(node, { expand: true, reveal: true });
        return;
      }
      selectTreeNode(id, { immediate: false });
      try { tree.focus({ preventScroll: true }); } catch (e) { tree.focus(); }
    });

    // table
    var grid = $('ct-grid');
    grid.addEventListener('keydown', tableKey);
    var rowsHost = $('ct-rows');
    rowsHost.addEventListener('click', function (ev) {
      var row = ev.target.closest('.dt-row');
      if (!row || S.live) return;
      var idx = parseInt(row.dataset.idx, 10);
      var item = tableList.items[idx];
      if (!item) return;
      selectRow(item, { focusGrid: true });
      if (ev.detail === 2 && item.is_dir) focusNode(item, { expand: true, reveal: true });
    });
    rowsHost.addEventListener('dblclick', function (ev) {
      var row = ev.target.closest('.dt-row');
      if (!row) return;
      var idx = parseInt(row.dataset.idx, 10);
      var item = tableList.items[idx];
      if (item && item.is_dir && !S.live) focusNode(item, { expand: true, reveal: true });
    });

    // Rich tooltips: delegated over the recycled rows, plus the tree and the
    // chart. A scroll or a leave hides the tip so nothing floats over a list
    // that has moved underneath it.
    rowsHost.addEventListener('pointerover', function (ev) { hoverRichTip(ev, 'table'); });
    rowsHost.addEventListener('pointerleave', hideRichTip);
    var tRows = $('tree-rows');
    if (tRows) {
      tRows.addEventListener('pointerover', function (ev) { hoverRichTip(ev, 'tree'); });
      tRows.addEventListener('pointerleave', hideRichTip);
    }
    var ctScroll = $('ct-scroll');
    if (ctScroll) ctScroll.addEventListener('scroll', hideRichTip, { passive: true });
    var treeScroll = $('tree-scroll');
    if (treeScroll) treeScroll.addEventListener('scroll', hideRichTip, { passive: true });
    window.addEventListener('resize', hideRichTip, { passive: true });
    document.addEventListener('pointerdown', function () { lastInput = 'pointer'; }, true);
    document.addEventListener('keydown', function (ev) {
      if (ev.key !== 'Control' && ev.key !== 'Shift' && ev.key !== 'Alt' && ev.key !== 'Meta') lastInput = 'keyboard';
    }, true);
    document.addEventListener('focusin', function (ev) {
      var t = ev.target;
      if (t === $('ct-grid') || t === $('tree-grid') || t === $('tm-wrap') || t === $('treemap')) focusRichTip();
    });
    document.addEventListener('focusout', function (ev) {
      var t = ev.target;
      if (t === $('ct-grid') || t === $('tree-grid') || t === $('tm-wrap') || t === $('treemap')) hideRichTip();
    });

    // header sorting/resizing
    var head = $('ct-head');
    head.addEventListener('click', function (ev) {
      if (ev.target.closest('.grip')) return;
      var th = ev.target.closest('.th');
      if (!th || !th.dataset.col || !th.classList.contains('sortable')) return;
      setSort(th.dataset.col);
    });
    head.addEventListener('keydown', function (ev) {
      var th = ev.target.closest('.th');
      if (!th) return;
      if ((ev.key === 'Enter' || ev.key === ' ') && th.dataset.col && th.classList.contains('sortable')) {
        ev.preventDefault();
        setSort(th.dataset.col);
        return;
      }
      if (ev.key === 'ArrowRight' || ev.key === 'ArrowLeft') {
        ev.preventDefault();
        var cells = Array.prototype.slice.call(head.querySelectorAll('.th'));
        var i = cells.indexOf(th);
        var j = ev.key === 'ArrowRight' ? Math.min(cells.length - 1, i + 1) : Math.max(0, i - 1);
        if (cells[j]) cells[j].focus();
      }
    });
    head.addEventListener('pointerdown', function (ev) {
      var grip = ev.target.closest('.grip');
      if (!grip) return;
      ev.preventDefault();
      ev.stopPropagation();
      var key = grip.dataset.grip;
      var th = grip.closest('.th');
      var col = null;
      for (var ci = 0; ci < COLS.length; ci++) if (COLS[ci].key === key) { col = COLS[ci]; break; }
      var minW = col ? (col.min || 40) : 40;
      var startX = ev.clientX;
      var startW = th.getBoundingClientRect().width;
      var dt = $('ct-grid');
      dt.classList.add('resizing');
      function move(e) {
        var w = Math.max(minW, startW + (e.clientX - startX));
        S.colW[key] = Math.round(w);
        applyCols();
      }
      function up() {
        document.removeEventListener('pointermove', move);
        document.removeEventListener('pointerup', up);
        dt.classList.remove('resizing');
        // Persist immediately: a reload must reproduce exactly what was dragged.
        storeSet('volundex.cols', JSON.stringify(S.colW));
      }
      document.addEventListener('pointermove', move);
      document.addEventListener('pointerup', up);
    });
    head.addEventListener('dblclick', function (ev) {
      var grip = ev.target.closest('.grip');
      if (!grip) return;
      delete S.colW[grip.dataset.grip];
      storeSet('volundex.cols', JSON.stringify(S.colW));
      applyCols();
    });

    // scroll: virtual rows + header sync
    $('ct-scroll').addEventListener('scroll', syncHeadScroll, { passive: true });
    $('ct-scroll').addEventListener('scroll', function () {
      var g = $('ct-grid'), sc = $('ct-scroll');
      var on = sc.scrollTop > 1;
      if (g && g.classList.contains('scrolled') !== on) g.classList.toggle('scrolled', on);
    }, { passive: true });
    if (window.ResizeObserver) {
      var ro = new ResizeObserver(function () { applyCols(); });
      ro.observe($('ct-scroll'));
    } else {
      window.addEventListener('resize', applyCols);
    }

    // find
    var findQ = $('find-q');
    findQ.addEventListener('input', debounce(runFind, 220));
    findQ.addEventListener('keydown', function (ev) {
      if (ev.key === 'Escape') { ev.preventDefault(); exitFind(); }
      if (ev.key === 'Enter') { ev.preventDefault(); runFind(); }
      if (ev.key === 'ArrowDown') {
        ev.preventDefault();
        setSearchPop(true);
      }
    });
    var histBtn = $('find-hist-btn');
    if (histBtn) histBtn.addEventListener('click', function (ev) {
      ev.stopPropagation();
      setSearchPop($('find-hist').hidden);
    });
    ['find-min', 'find-age', 'find-kind', 'find-content'].forEach(function (id) {
      var n = $(id);
      if (!n) return;
      n.addEventListener('change', refilterFind);
      n.addEventListener('input', debounce(refilterFind, 250));
    });

    $('view-children').addEventListener('click', function () {
      if (S.mode === 'children') return;
      S.mode = 'children';
      setSeg('children');
      if (S.focus) focusNode(S.focus, { keepMode: true });
      else renderTable();
    });
    $('view-flat').addEventListener('click', enterFlat);

    $('home-btn').addEventListener('click', function () { if (S.scanId) goStart(); });

    // filters: one button opens the row, and says so when something is set
    var fBtn = $('flt-btn'), fBar = $('flt-bar');
    function syncFilters(open) {
      fBar.hidden = !open;
      fBtn.setAttribute('aria-expanded', open ? 'true' : 'false');
      storeSet('volundex.filters', open ? '1' : '0');
    }
    function markFilters() {
      var on = $('find-age').value !== '0' || $('find-kind').value !== 'all' || $('flt-group').value !== '' ||
        $('flt-hideempty').checked || $('find-content').checked || !!$('flt-minsize').value.trim();
      fBtn.classList.toggle('is-on', on);
    }
    fBtn.addEventListener('click', function () { syncFilters(fBar.hidden); });
    if (storeGet('volundex.filters', '0') === '1') syncFilters(true);
    ['input', 'change', 'click'].forEach(function (t) { fBar.addEventListener(t, function () { setTimeout(markFilters, 0); }); });
    // One size field for both jobs: the rows on screen and the next search.
    $('flt-minsize').addEventListener('input', function () {
      $('find-min').value = this.value;
      if ($('find-q').value.trim()) ['input', 'change'].forEach(function (t) { $('find-min').dispatchEvent(new Event(t, { bubbles: true })); });
    });

    // exports
    var expMenu = $('exports');
    if (expMenu) {
      document.addEventListener('click', function (ev) {
        if (expMenu.open && (!expMenu.contains(ev.target) || ev.target.closest('.xbtn'))) expMenu.open = false;
      });
      expMenu.addEventListener('keydown', function (ev) {
        if (ev.key !== 'Escape' || !expMenu.open) return;
        expMenu.open = false;
        expMenu.querySelector('summary').focus();
        ev.stopPropagation();
      });
    }
    EXPORT_FORMATS.forEach(function (f) {
      var a = $('exp-' + f);
      if (!a) return;
      a.addEventListener('click', function (ev) {
        if (a.getAttribute('aria-disabled') === 'true') { ev.preventDefault(); toast(xlate('toast-scan-first', 'Scan something first'), 'bad'); }
      });
    });

    wireCtx();

    // treemap
    var cv = $('treemap');
    cv.addEventListener('mousemove', tmHover);
    cv.addEventListener('mouseleave', function () {
      hideRichTip();
      if (S.tmHover && S.tmMode === 'rings') scheduleTreemap();
      S.tmHover = null;
      layout(cv).cursor = 'default';
    });
    $('tm-export').addEventListener('click', exportTreemapPng);
    cv.addEventListener('click', function (ev) {
      if (S.live) return;
      if (tmHubHit(ev)) { tmUp(); return; }
      var r = cv.getBoundingClientRect();
      var hit = tmHit(ev.clientX - r.left, ev.clientY - r.top);
      if (hit) selectFromTreemap(hit);
    });
    cv.addEventListener('dblclick', function (ev) {
      if (S.live) return;
      var r = cv.getBoundingClientRect();
      var hit = tmHit(ev.clientX - r.left, ev.clientY - r.top);
      if (!hit) return;
      if (hit.other) { toast(xlatef('toast-tile-groups', [tmOtherLabel(hit)], 'That tile groups {0}. Zoom into the folder to see them.')); return; }
      if (hit.node.is_dir) drillTreemap(hit.node.id, hit);
    });
    // The focusable group wrapper owns the keyboard and the accessible
    // name; the canvas inside stays the role="img" drawing surface.
    var tmWrap = $('tm-wrap');
    if (tmWrap) {
      tmWrap.addEventListener('keydown', tmKey);
      tmWrap.addEventListener('keydown', function () { if (richTipVisible()) focusRichTip(); });
      tmWrap.addEventListener('focus', function () {
        if (S.tmPick < 0 && S.tmTop.length) {
          S.tmPick = 0;
          tmSpeak(S.tmTop[0]);
          scheduleTreemap();
        }
      });
    }
    if (window.ResizeObserver) new ResizeObserver(scheduleTreemap).observe($('tm-wrap'));
    // Low windows have room for the map or the inspector, not for both.
    $('insp-show').addEventListener('click', function () {
      $('pane-right').classList.add('show-insp');
      $('insp-hide').focus();
    });
    $('insp-hide').addEventListener('click', function () {
      $('pane-right').classList.remove('show-insp');
      $('insp-show').focus();
      scheduleTreemap();
    });

    // narrow-screen pane buttons
    var pl = $('pane-left-toggle'), pr = $('pane-right-toggle');
    if (pl) pl.addEventListener('click', function () { togglePane('left'); });
    if (pr) pr.addEventListener('click', function () { togglePane('right'); });

    // dock
    var DOCK_ORDER = ['extensions', 'groups', 'owners', 'ages', 'top', 'dupes', 'diff', 'history'];
    var DOCK_TITLES = {
      extensions: 'dock-title-extensions',
      groups: 'dock-title-groups',
      owners: 'dock-title-owners',
      ages: 'dock-title-ages',
      top: 'dock-title-top',
      dupes: 'dock-title-dupes',
      diff: 'dock-title-diff',
      history: 'dock-title-history'
    };
    DOCK_ORDER.forEach(function (t) {
      var btn = $('tab-' + t);
      if (!btn) return;
      btn.title = xlate(DOCK_TITLES[t] || t);
      btn.addEventListener('click', function () { selectDock(t); });
      // Keep the focused tab inside the scrollable strip at narrow widths
      // (also covers programmatic focus and tabbing into the selected tab).
      btn.addEventListener('focus', function () {
        try { if (btn.scrollIntoView) btn.scrollIntoView({ block: 'nearest', inline: 'nearest' }); } catch (e) {}
      });
      btn.addEventListener('keydown', function (ev) {
        if (ev.key !== 'ArrowRight' && ev.key !== 'ArrowLeft' && ev.key !== 'Home' && ev.key !== 'End') return;
        ev.preventDefault();
        var i = DOCK_ORDER.indexOf(t);
        var j = ev.key === 'Home' ? 0
          : ev.key === 'End' ? DOCK_ORDER.length - 1
          : ev.key === 'ArrowRight' ? (i + 1) % DOCK_ORDER.length
          : (i - 1 + DOCK_ORDER.length) % DOCK_ORDER.length;
        selectDock(DOCK_ORDER[j]);
        var nb = $('tab-' + DOCK_ORDER[j]);
        if (nb) {
          nb.focus();
          try { if (nb.scrollIntoView) nb.scrollIntoView({ block: 'nearest', inline: 'nearest' }); } catch (e) {}
        }
      });
    });

    // ---- view filters, cost, groups editor and the age axis
    var fltGroup = $('flt-group');
    if (fltGroup) fltGroup.addEventListener('change', function () { applyGroupFilter(this.value); });

    var fltEmpty = $('flt-hideempty');
    if (fltEmpty) fltEmpty.addEventListener('change', function () {
      S.filters.hideEmpty = this.checked;
      persistFilters();
      refreshTable();
    });

    var fltMin = $('flt-minsize');
    if (fltMin) {
      var applyMin = function () {
        S.filters.minText = fltMin.value;
        var raw = String(fltMin.value || '').trim();
        var parsed = parseSize(fltMin.value);
        var ok = !raw || parsed > 0;
        setFieldError(fltMin, 'flt-minsize-err', ok ? '' : function () {
          return xlate('err-size-format', 'Enter a size such as 500M, 1,5G or 1.5T');
        }, fltMin.parentNode);
        S.filters.minSize = ok ? parsed : 0;
        persistFilters();
        refreshTable();
      };
      fltMin.addEventListener('input', debounce(applyMin, 220));
      fltMin.addEventListener('change', applyMin);
      fltMin.addEventListener('keydown', function (ev) {
        if (ev.key === 'Enter') { ev.preventDefault(); applyMin(); }
      });
    }

    var fltClear = $('flt-clear');
    if (fltClear) fltClear.addEventListener('click', clearFilters);

    var costRate = $('cost-rate');
    if (costRate) {
      var applyRate = function () { setPriceFrom(costRate.value); };
      costRate.addEventListener('input', debounce(applyRate, 220));
      costRate.addEventListener('change', applyRate);
      costRate.addEventListener('keydown', function (ev) {
        if (ev.key === 'Enter') { ev.preventDefault(); applyRate(); }
      });
    }
    var costCur = $('cost-cur');
    if (costCur) costCur.addEventListener('input', debounce(function () {
      S.currency = String(costCur.value || '').slice(0, 3) || '$';
      storeSet('volundex.currency', S.currency);
      refreshTable();
      updateStatus();
    }, 200));

    // ---- display options: highlight legend, column chooser, Δ Size
    var hlBtn = $('hl-btn');
    if (hlBtn) hlBtn.addEventListener('click', function (ev) {
      ev.stopPropagation();
      setViewBar('hl-bar', $('hl-bar').hidden);
    });
    var colBtn = $('col-btn');
    if (colBtn) colBtn.addEventListener('click', function (ev) {
      ev.stopPropagation();
      setViewBar('col-bar', $('col-bar').hidden);
    });
    [['hl-big', 'big'], ['hl-compress', 'compress'], ['hl-long', 'longPath']].forEach(function (pair) {
      var b = $(pair[0]);
      if (b) b.addEventListener('click', function () { setHighlightRule(pair[1]); });
    });
    var hlThr = $('hl-threshold');
    if (hlThr) {
      var applyThr = function () { setHighlightThreshold(hlThr.value); };
      hlThr.addEventListener('change', applyThr);
      hlThr.addEventListener('keydown', function (ev) {
        if (ev.key === 'Enter') { ev.preventDefault(); applyThr(); }
      });
    }
    var colReset = $('col-reset');
    if (colReset) colReset.addEventListener('click', showAllCols);
    var deltaBtn = $('delta-btn');
    if (deltaBtn) deltaBtn.addEventListener('click', function () { setDelta(!S.delta.on); });

    // ---- expand the tree by level or by size
    var exBtn = $('tree-expand');
    if (exBtn) exBtn.addEventListener('click', function () {
      var bar = $('expand-bar');
      var open = bar.hidden;
      bar.hidden = !open;
      exBtn.setAttribute('aria-expanded', open ? 'true' : 'false');
      if (open) {
        var inp = $('xp-levels');
        if (inp) { inp.focus(); if (inp.select) inp.select(); }
      }
    });
    var xpLevels = $('xp-levels-go');
    if (xpLevels) xpLevels.addEventListener('click', function () {
      expandStart('levels', $('xp-levels').value);
    });
    var xpSize = $('xp-size-go');
    if (xpSize) xpSize.addEventListener('click', function () {
      expandStart('size', parseSize($('xp-minsize').value));
    });
    ['xp-levels', 'xp-minsize'].forEach(function (id) {
      var n = $(id);
      if (!n) return;
      n.addEventListener('keydown', function (ev) {
        if (ev.key !== 'Enter') return;
        ev.preventDefault();
        if (id === 'xp-levels') expandStart('levels', n.value);
        else expandStart('size', parseSize(n.value));
      });
    });

    var grpBody = $('grp-body');
    if (grpBody) grpBody.addEventListener('click', function (ev) {
      var hit = ev.target.closest('[data-group]');
      if (hit) setGroupFilter(hit.dataset.group);
    });

    var grpEdit = $('grp-edit');
    if (grpEdit) grpEdit.addEventListener('click', function () {
      var box = $('grp-editor');
      var open = box.hidden;
      box.hidden = !open;
      grpEdit.setAttribute('aria-expanded', open ? 'true' : 'false');
      this.textContent = open ? xlate('grp-done', 'Done editing') : xlate('grp-edit', 'Edit groups');
      if (open) {
        renderGroupEditor();
        var first = box.querySelector('textarea');
        if (first) first.focus();
      }
    });
    var grpApply = $('grp-apply');
    if (grpApply) grpApply.addEventListener('click', applyGroupEditor);
    var grpReset = $('grp-reset');
    if (grpReset) grpReset.addEventListener('click', resetGroupTable);

    var ownRefresh = $('own-refresh');
    if (ownRefresh) ownRefresh.addEventListener('click', function () { loadOwners(true); });

    var ageApply = function () {
      if (!readAgeInputs()) { toast(xlate('toast-age-cuts', 'Cut points must be whole days, in ascending order'), 'bad'); return; }
      loadAges(true);
    };
    ['age-b1', 'age-b2', 'age-b3', 'age-b4'].forEach(function (id) {
      var n = $(id);
      if (!n) return;
      n.addEventListener('input', clearAgeErrors);
      n.addEventListener('change', ageApply);
      n.addEventListener('keydown', function (ev) {
        if (ev.key === 'Enter') { ev.preventDefault(); ageApply(); }
      });
    });
    var ageReset = $('age-reset');
    if (ageReset) ageReset.addEventListener('click', function () {
      S.ageBounds = [30, 365, 1095, 1825];
      storeSet('volundex.ageBounds', S.ageBounds.join(','));
      syncAgeInputs();
      loadAges(true);
    });

    $('dup-find').addEventListener('click', findDuplicates);
    $('diff-compare').addEventListener('click', runDiff);
    $('diff-snapshot').addEventListener('click', takeSnapshot);
    $('diff-refresh').addEventListener('click', function () { loadSnapshots().then(renderDiffState); });
    var hsRefresh = $('hs-refresh');
    if (hsRefresh) hsRefresh.addEventListener('click', function () { loadHistoryPanel(true); });
    $('dup-body').addEventListener('click', function (ev) {
      var cell = ev.target.closest('[data-path]');
      if (cell) copyText(cell.dataset.path);
    });
    $('top-body').addEventListener('click', function (ev) {
      var cell = ev.target.closest('[data-path]');
      if (cell) copyText(cell.dataset.path);
    });

    $('dock-toggle').addEventListener('click', function () {
      var dock = $('dock');
      setDockCollapsed(!dock.classList.contains('collapsed'), true);
    });

    // multi-root comparison strip: sortable headers, row click jumps to root
    var msHead = $('multi-strip-head');
    if (msHead) msHead.addEventListener('click', function (ev) {
      var b = ev.target.closest('[data-msort]');
      if (!b) return;
      var k = b.dataset.msort;
      if (S.multiSort.key === k) S.multiSort.order = S.multiSort.order === 'asc' ? 'desc' : 'asc';
      else { S.multiSort.key = k; S.multiSort.order = k === 'name' ? 'asc' : 'desc'; }
      renderMultiStrip();
    });
    var msRows = $('multi-strip-rows');
    if (msRows) msRows.addEventListener('click', function (ev) {
      var row = ev.target.closest('.ms-row');
      if (!row) return;
      var id = parseInt(row.dataset.id, 10);
      if (!S.byId[id]) return;
      selectTreeNode(id, { immediate: true, expand: true, reveal: true });
    });

    wireGutter($('gutter-l'), 'x', getLeft, setLeft, 16, 180, 760);
    wireGutter($('gutter-r'), 'x', getRight, setRight, 16, 300, 820);
    wireGutter($('gutter-rv'), 'y', getInspH, setInspH, 16, 140, 620);
    wireGutter($('dock-gutter'), 'y', getDockH, setDockH, 16, 90, 520);

    window.addEventListener('pagehide', function () { flushStore(); savePrefs(true); });

    document.addEventListener('keydown', function (ev) {
      // Ctrl+C on the contents table copies the selected row as TSV. A real
      // text selection, a form field or a modifier we do not own falls through
      // to the browser's own copy.
      if ((ev.ctrlKey || ev.metaKey) && !ev.altKey && !ev.shiftKey &&
          (ev.key === 'c' || ev.key === 'C')) {
        var tgt = ev.target;
        var tag = tgt && tgt.tagName ? tgt.tagName : '';
        if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT' || (tgt && tgt.isContentEditable)) return;
        var selTxt = '';
        try { selTxt = window.getSelection ? String(window.getSelection()) : ''; } catch (e) { selTxt = ''; }
        if (selTxt) return;
        var grid = $('ct-grid');
        if (!grid || !tgt || !(tgt === grid || grid.contains(tgt))) return;
        if (!S.rowSel) return;
        ev.preventDefault();
        copySelection();
        return;
      }
      // "/" focuses the search field unless the user is already typing, a
      // modal is open, or a modifier is held. The input carries
      // aria-keyshortcuts="/". Wired in boot(), so the shortcut only exists
      // once the app is ready.
      if (shortcutsOn() && ev.key === '/' && !ev.ctrlKey && !ev.metaKey && !ev.altKey && !ev.shiftKey &&
          !ev.isComposing && !ev.defaultPrevented) {
        var st = ev.target;
        var stag = st && st.tagName ? st.tagName : '';
        var openModal = $('help-modal');
        if (openModal && !openModal.hidden) return;
        var openDlg = null;
        try { openDlg = document.querySelector('dialog[open]'); } catch (e) { openDlg = null; }
        if (openDlg) return;
        if (stag === 'INPUT' || stag === 'TEXTAREA' || stag === 'SELECT' || (st && st.isContentEditable)) return;
        var fq = $('find-q');
        if (fq) { ev.preventDefault(); fq.focus(); if (fq.select) fq.select(); }
        return;
      }
      if (ev.key === 'Escape') {
        // Topmost layer first: the modal covers everything else.
        var hm = $('help-modal');
        if (hm && !hm.hidden) { showHelp(false); return; }
        if (richTipVisible()) { hideRichTip(); return; }
        var pop = $('recent-pop');
        if (pop && !pop.hidden) { showRecent(false); return; }
        if (S.fhOpen) { setSearchPop(false); return; }
        var hb = $('hl-bar');
        if (hb && !hb.hidden) { setViewBar('hl-bar', false); var hbb = $('hl-btn'); if (hbb) hbb.focus(); return; }
        var cb = $('col-bar');
        if (cb && !cb.hidden) { setViewBar('col-bar', false); var cbb = $('col-btn'); if (cbb) cbb.focus(); return; }
        var xb = $('expand-bar');
        if (xb && !xb.hidden) {
          xb.hidden = true;
          var xbb = $('tree-expand');
          if (xbb) { xbb.setAttribute('aria-expanded', 'false'); xbb.focus(); }
          return;
        }
        hideBanner();
      }
    });

    if (window.matchMedia) {
      var mq = window.matchMedia('(prefers-color-scheme: light)');
      var onChange = function () {
        if ((document.documentElement.getAttribute('data-theme') || 'auto') === 'auto') {
          applyTheme('auto');
        }
      };
      if (mq.addEventListener) mq.addEventListener('change', onChange);
    }
  }

  // ------------------------------------------------------------ shortcuts
  // The "/" accelerator focuses the find field from anywhere; it is optional
  // (WCAG 2.1.4) and the off switch lives in the Help/About panel.
  function shortcutsOn() { return S.shortcuts !== false; }
  function applyShortcuts(on, save) {
    S.shortcuts = on !== false;
    if (save !== false) storeSet(SHORTCUTS_KEY, S.shortcuts ? '1' : '0');
    var cb = $('opt-shortcuts');
    if (cb) cb.checked = S.shortcuts;
    var fq = $('find-q');
    if (fq) {
      if (S.shortcuts) fq.setAttribute('aria-keyshortcuts', '/');
      else fq.removeAttribute('aria-keyshortcuts');
    }
  }

  // ------------------------------------------------------------ language switch
  function setLocale(loc) {
    if (LOCALES.indexOf(loc) < 0) loc = 'en';
    locale = loc;
    fmtCache.loc = null;       // rebuild the Intl number/date formatters
    storeSet(LOCALE_KEY, loc);
    applyI18n();
    refreshChrome();
    if (S.ready) refreshTable();
  }

  // Repaint every string the scripts write themselves; data-i18n already
  // handled the static markup. Runs only on a language switch, never on the
  // render path.
  function refreshChrome() {
    applyComplexity(S.complexity, false);
    if (S.conn) setConn(S.conn.state, S.conn.label);
    applyTheme(document.documentElement.getAttribute('data-theme') || 'auto');
    applyDensity(document.documentElement.getAttribute('data-density') || 'comfortable');
    applyTmMode(S.tmMode, false);
    var dock = $('dock');
    setDockCollapsed(!!(dock && dock.classList.contains('collapsed')), false);
    renderScanTabs();
    syncPathTitle($('scan-path'));
    refreshXpStatus();
    if (S.scan) updateTelemetry(S.scan);
    updateStatus();
    fillGroupSelect();
    renderInspector();
    updateTreeFooter();
    updateEmptyTips();
    syncWelcomeShortcuts();
    // Short-lived messages describe a past action in the previous language.
    $('toasts').replaceChildren();
    renderBanner();
    refreshFieldErrors();
    syncBrandMeta(S.meta);
    updateExports();
    renderRecent();
    updateTmMeta();
    renderTmCrumb();
    if (!S.ready) setDockIdleStates();
    var geBox = $('grp-editor'), geBtn = $('grp-edit');
    if (geBox && geBtn) geBtn.textContent = geBox.hidden ? xlate('grp-edit', 'Edit groups') : xlate('grp-done', 'Done editing');
    renderTableState();
    renderDiffState();
    renderSchedules();
    renderHistoryLog();
    applyShortcuts(S.shortcuts, false);
    syncHighlight(false);
    buildColList();
    syncDelta();
    updateFilterSummary();
    if (S.ready) rebuildTree();
    if ($('tm-legend') && !$('tm-legend').hidden) renderTmLegend(true);
    if (S.dockData.ext) { renderExtensions(); renderGroups(); }
    if (S.dockData.owners) renderOwners();
    if (S.dockData.ages && S.dockTab === 'ages') renderAges();
    if (S.dockData.top) renderTop();
    if (S.fhOpen) renderSearchPop();
    fillHelpMeta(S.meta);
    scheduleTreemap();
  }

  // -------------------------------------------------------------------- boot
  function boot() {
    locale = detectLocale();
    applyI18n();
    xpStatusDefault();
    S.shortcuts = storeGet(SHORTCUTS_KEY, '1') !== '0';
    applyShortcuts(S.shortcuts, false);
    var theme = storeGet('volundex.theme', 'auto');
    var density = storeGet('volundex.density', 'comfortable');
    applyTheme(theme);
    applyDensity(density);
    applyComplexity(storeGet(COMPLEXITY_KEY, 'normal'), false);

    try { S.colW = JSON.parse(storeGet('volundex.cols', '{}')) || {}; } catch (e) { S.colW = {}; }
    loadViewPrefs();
    loadHighlightPrefs();
    loadColVis();
    S.delta.on = storeGet(DELTA_KEY, '') === '1';
    loadSearchStore();
    applyTmMode(storeGet(TM_MODE_KEY, 'rings'), false);
    // Last scan path: pre-fill the field so reload-and-rescan is one Enter
    // away. It wins over the markup default (C:\) but never over user typing.
    var lastPath = storeGet('volundex.lastPath', '');
    var pathInput = $('scan-path');
    if (lastPath && pathInput && pathInput.value.trim() === 'C:\\') pathInput.value = lastPath;
    syncPathTitle(pathInput);

    layout(document.documentElement).setProperty('--insp-h', readPx('volundex.insp', 216) + 'px');
    layout(document.documentElement).setProperty('--dock-h', readPx('volundex.dock', 150) + 'px');
    layout($('split')).setProperty('--w-left', readPx('volundex.left', 302) + 'px');
    layout($('split')).setProperty('--w-right', readPx('volundex.right', defaultRightWidth()) + 'px');

    treeList = new VirtualList({
      scroll: $('tree-scroll'),
      canvas: $('tree-canvas'),
      host: $('tree-rows'),
      rowH: treeRowHeight(),
      create: makeTreeRow,
      fill: fillTreeRow
    });

    tableList = new VirtualList({
      scroll: $('ct-scroll'),
      canvas: $('ct-canvas'),
      host: $('ct-rows'),
      rowH: tableRowHeight(),
      create: makeTableRow,
      fill: fillTableRow
    });

    buildTableHead();
    buildColList();
    syncHighlight(false);
    syncDelta();
    updateEmptyTips();
    wireEvents();
    syncViewControls();
    renderScanTabs();
    dockPref = storeGet('volundex.dockCollapsed', '');
    // Side-pane choice is persisted too; empty means "follow the viewport".
    var plp = storeGet('volundex.paneLeft', '');
    var prp = storeGet('volundex.paneRight', '');
    paneLeftPref = plp === '1' ? true : (plp === '0' ? false : null);
    paneRightPref = prp === '1' ? true : (prp === '0' ? false : null);
    applyPaneDefaults();
    applyDockDefault();
    scheduleTreemap();
    showWelcome(true);
    setConn('busy', 'connecting');
    // A spent sign-in key has no business staying in the address bar.
    if (/[?&](key|token)=/.test(location.search)) history.replaceState(null, '', location.pathname);
    loadMeta();
    loadDrives();
    loadRecent();
    loadSnapshots().then(renderDiffState);
    updateExports();

    // Fallback for environments without ResizeObserver
    window.addEventListener('resize', function () {
      // Until somebody drags the divider, the map follows the window.
      if (!storeGet('volundex.right', '')) layout($('split')).setProperty('--w-right', defaultRightWidth() + 'px');
      applyPaneDefaults();
      applyDockDefault();
      applyCols();
      syncPathTitle($('scan-path'));
      scheduleTreemap();
      if (window.innerWidth >= 1100) {
        setLeft(getLeft(), true);
        setRight(getRight(), true);
      }
    });
  }

  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', boot);
  else boot();
})();
