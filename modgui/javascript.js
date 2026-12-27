/* Copyright (C) 2026 Robert Amstadt
 * SPDX-License-Identifier: GPL-3.0-only
 */
/* ===========================================================================
   Rainbow Meter - modgui behaviour

   level and active_pair are OUTPUT control ports. mod-ui has no declarative
   widget for those: modgui:monitoredOutputs makes it issue monitor_output to
   mod-host and forward the values here, and setOutputPortValue then only calls
   triggerJS. So this file is the entire route from the DSP to the pedal face -
   without it the ladder never lights and the readout never moves, with nothing
   logged anywhere.

   State lives on event.data, not in closure variables: mod-ui caches one
   compiled callback per plugin and shares it across instances (modgui.js:156),
   so closure state would leak between two Rainbow Meters on the same
   pedalboard. event.data is per instance.
   =========================================================================== */

function (event, funcs) {

    /* ---------------------------------------------------------------------
       The colour ladder.

       This table is a COPY of BAND_EDGE_DB in rainbow_meter.c. The plugin
       decides the footswitch LED's colour from its copy and this decides the
       face's from this one; if they drift, the pedal's two displays disagree
       about the same signal and neither can be trusted. Change one, change the
       other.

       Lower edge of each band in dBFS, quietest first. Below the first edge
       nothing is lit - the LED is dark there too.
       --------------------------------------------------------------------- */
    var BAND_EDGE_DB = [-60.0, -45.0, -33.0, -21.0, -12.0, -3.0];

    /* Matches LEVEL_FLOOR_DB in rainbow_meter.c: the value the plugin reports
       for silence and while a press confirmation is showing. Displayed as a
       dash rather than as "-90", which would read as a measurement. */
    var LEVEL_FLOOR_DB = -90.0;

    var data = event.data;

    if (!data.initialised) {
        data.initialised = true;
        data.band = null;
        data.pair = null;
    }

    /* Which band a level in dB falls in, or -1 below the ladder. Same walk as
       band_for_peak() in the C. */
    function bandFor(db) {
        var band = -1;
        for (var i = 0; i < BAND_EDGE_DB.length; i++) {
            if (db >= BAND_EDGE_DB[i]) {
                band = i;
            }
        }
        return band;
    }

    /* Light exactly one segment, or none. The segments carry data-band with the
       plugin's numbering, so this never has to reason about DOM order - the
       ladder is drawn loudest-first and numbered quietest-first. */
    function showBand(band) {
        if (band === data.band) {
            return;
        }
        data.band = band;

        var segs = event.icon.find('.rm-seg');
        segs.each(function () {
            var el = $(this);
            var n = parseInt(el.attr('data-band'), 10);
            el.toggleClass('rm-lit', n === band);
        });
    }

    function showLevel(db) {
        var text = (db <= LEVEL_FLOOR_DB) ? '--' : db.toFixed(1);
        event.icon.find('.rm-level').text(text);
    }

    function showPair(pair) {
        if (pair === data.pair) {
            return;
        }
        data.pair = pair;

        event.icon.find('.rm-pair-a').toggleClass('rm-lit', pair === 1);
        event.icon.find('.rm-pair-b').toggleClass('rm-lit', pair === 2);
    }

    function handleLevel(db) {
        showLevel(db);
        showBand(bandFor(db));
    }

    if (event.type === 'start') {
        /* The opening sweep reports every port's current value. A pedalboard
           that has just loaded has not metered anything yet, so this is
           normally the floor - it is applied anyway so the face starts in a
           defined state rather than showing the markup's placeholders. */
        var ports = event.ports || {};
        for (var i in ports) {
            if (ports[i].symbol === 'level') {
                handleLevel(ports[i].value);
            } else if (ports[i].symbol === 'active_pair') {
                showPair(Math.round(ports[i].value));
            }
        }
        return;
    }

    if (event.type !== 'change') {
        return;
    }

    /* Patch-parameter changes arrive with a uri instead of a symbol. */
    if (typeof event.symbol !== 'string') {
        return;
    }

    if (event.symbol === 'level') {
        handleLevel(event.value);
        return;
    }

    if (event.symbol === 'active_pair') {
        showPair(Math.round(event.value));
        return;
    }

    /* select is a trigger the user pressed on screen. The DSP acts on it and
       answers on active_pair; there is nothing to do here. */
}
