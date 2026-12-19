// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

["islamic", "ISLAMIC"].forEach(calendar => {
  assertEquals(
      "islamic-tbla",
      new Intl.DateTimeFormat("en", {calendar}).resolvedOptions().calendar);
  assertEquals(
      "islamic-tbla",
      new Intl.DateTimeFormat("en-u-ca-" + calendar)
          .resolvedOptions()
          .calendar);
});

["islamic-rgsa", "ISLAMIC-RGSA"].forEach(calendar => {
  const option = new Intl.DateTimeFormat("en", {calendar}).resolvedOptions();
  assertEquals("en", option.locale);
  assertEquals("gregory", option.calendar);

  const extension =
      new Intl.DateTimeFormat("en-u-ca-" + calendar).resolvedOptions();
  assertEquals("en", extension.locale);
  assertEquals("gregory", extension.calendar);

  const override =
      new Intl.DateTimeFormat("en-u-ca-hebrew", {calendar}).resolvedOptions();
  assertEquals("en-u-ca-hebrew", override.locale);
  assertEquals("hebrew", override.calendar);
});

const calendars = new Intl.Locale("ar-SA").getCalendars();
assertFalse(calendars.includes("islamic"));
assertFalse(calendars.includes("islamic-rgsa"));
