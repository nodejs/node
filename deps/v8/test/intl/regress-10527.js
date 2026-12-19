// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Test date format in  Islamic calendar of dates prior
// to 0622-07-18
// On Android, islamic calendar is only available on ar
// and fa locales.
let dateOK = new Date (Date.UTC(622, 6, 18));
let dateKO = new Date (Date.UTC(622, 6, 17));
let dateDisplay = new Intl.DateTimeFormat (
    'ar-u-ca-islamic',
    { timeZone : 'UTC', year : 'numeric', month :'long',
      day : 'numeric', weekday : 'long' });
assertEquals("Thu, 18 Jul 0622 00:00:00 GMT",
    dateOK.toUTCString(), "dateOK.toUTCString()");
assertEquals("Wed, 17 Jul 0622 00:00:00 GMT",
    dateKO.toUTCString(), "dateKO.toUTCString()");
assertEquals("الخميس، 1 محرم 1 هـ",
    dateDisplay.format(dateOK), "dateDisplay.format(dateOK)");
assertEquals("الأربعاء، 29 ذو الحجة 0 هـ",
    dateDisplay.format(dateKO), "dateDisplay.format(dateKO)");
