// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

["islamic", "islamic-rgsa", "ISLAMIC", "ISLAMIC-RGSA"].forEach(calendar => {
  assertEquals(
      "islamic-tbla",
      new Intl.DateTimeFormat("en", {calendar}).resolvedOptions().calendar);
  assertEquals(
      "islamic-tbla",
      new Intl.DateTimeFormat("en-u-ca-" + calendar)
          .resolvedOptions()
          .calendar);
});

const calendars = new Intl.Locale("ar-SA").getCalendars();
assertFalse(calendars.includes("islamic"));
assertFalse(calendars.includes("islamic-rgsa"));
