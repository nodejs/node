'use strict';

const {
  // @ts-ignore
  ObjectEntries,
  // @ts-ignore
  ObjectKeys,
} = primordials;

const {
  codes: {
    // @ts-ignore
    ERR_INVALID_STATE,
  },
} = require('internal/errors');

// === SHARED CAPSULE CODE ===


// Ported from libquiche, QuicStreamIdManager so their license applies to the original in C++
// and the javascript translation
// Copyright (c) 2018 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium  file.
// changes made after the translation are covered by the main license of this package

// A record for a registered stream.

/**
 * @typedef {object} Priority
 * @property {SendGroupId} sendGroupId The send group the stream belongs to.
 * @property {number} sendOrder The send order used for scheduling.
 */

/**
 * @typedef {bigint} SendGroupId
 */

/**
 * @typedef {number} SendOrder
 */

/**
 *
 * @param {StreamId} sendGroupId
 * @returns {string}
 */
function sendGroupIdToKey(sendGroupId) {
  return sendGroupId.toString();
}
/**
 * @typedef {bigint} StreamId
 */

/**
 *
 * @param {StreamId} streamId
 * @returns {string}
 */
function streamIdToKey(streamId) {
  return streamId.toString();
}

class StreamEntry {
  /**
   * @param {SendOrder} priority
   */
  constructor(priority) {
    this.priority = priority;
    /**
     * @type {number|undefined}
     */
    this.currentSequenceNumber = undefined;
  }

  scheduled() {
    return typeof this.currentSequenceNumber !== 'undefined';
  }
}

/**
 * @typedef {object} FullStreamEntry
 * @property {SendGroupId} iD The stream ID of the registered stream.
 * @property {StreamEntry} streamEntry The associated stream entry.
 */

/**
 * @typedef {object} ScheduleKey
 * @property {SendOrder} priority The priority of the scheduled entry.
 * @property {number} sequenceNumber The insertion sequence number used to break ties.
 */

// BTreeScheduler is a data structure that allows streams (and potentially other
// entities) to be scheduled according to the arbitrary priorities.  The API for
// using the scheduler can be used as follows:
//  - A stream has to be registered with a priority before being scheduled.
//  - A stream can be unregistered, or can be re-prioritized.
//  - A stream can be scheduled; that adds it into the queue.
//  - PopFront() will return the stream with highest priority.
//  - ShouldYield() will return if there is a stream with higher priority than
//    the specified one.
//
// The prioritization works as following:
//  - If two streams have different priorities, the higher priority stream goes
//    first.
//  - If two streams have the same priority, the one that got scheduled earlier
//    goes first. Internally, this is implemented by assigning a monotonically
//    decreasing sequence number to every newly scheduled stream.
//
// The Id type has to define operator==, be hashable via absl::Hash, and
// printable via operator<<; the Priority type has to define operator<.

/**
 *
 * @param {ScheduleKey} a
 * @param {ScheduleKey} b
 * @returns {number}
 */
function compareStreamEntries(a, b) {
  // for sort
  if (a.priority > b.priority) {
    return -1;
  } else if (a.priority === b.priority) {
    if (a.sequenceNumber > b.sequenceNumber) {
      return -1;
    } else if (a.sequenceNumber === b.sequenceNumber) {
      return 0;
    }
    return 1;

  }
  return 1;

}
/**
 *
 * @param {{scheduleKey: ScheduleKey}} a
 * @param {{scheduleKey: ScheduleKey}} b
 * @returns
 */

function compareFullStreamEntries(a, b) {
  return compareStreamEntries(a.scheduleKey, b.scheduleKey);
}

class BTreeScheduler {
  constructor() {
    // The map of currently registered streams.
    /**
     * @type {{[key: string]: StreamEntry}}
     */
    this.streams_ = {}; // Id, StreamEntry
    // The stream schedule, ordered starting from the highest priority stream.
    /**
     * @type {{scheduleKey: ScheduleKey, fullStreamEntry: FullStreamEntry}[]}
     */
    this.schedule_ = []; // ScheduleKey, FullStreamEntry

    // The counter that is used to ensure that streams with the same priority are
    // handled in the FIFO order.  Decreases with every write.
    this.currentWriteSequenceNumber_ = 0;
  }

  // Returns true if there are any streams registered.
  HasRegistered() {
    return ObjectKeys(this.streams_).length !== 0;
  }
  // Returns true if there are any streams scheduled.
  HasScheduled() {
    return ObjectKeys(this.schedule_).length !== 0;
  }
  // Returns the number of currently scheduled streams.
  NumScheduled() {
    return ObjectKeys(this.schedule_).length;
  }
  // Returns the total number of currently registered streams.
  NumRegistered() {
    return ObjectKeys(this.streams_).length;
  }

  // Counts the number of scheduled entries in the range [min, max].  If either
  // min or max is omitted, negative or positive infinity is assumed.

  /**
   * @param {number} min
   * @param {number} max
   * @returns {number}
   */
  NumScheduledInPriorityRange(min, max) {
    /* if (typeof min !== 'undefined' && typeof max !== 'undefined') {
    //QUICHE_DCHECK(*min <= *max);
  } */
    // This is reversed, since the schedule is ordered in the descending priority
    // order.
    const begin =
      typeof max !== 'undefined' ?
        this.schedule_.findIndex((el) => el.scheduleKey.priority <= max) :
        0;
    const end =
      typeof min !== 'undefined' ?
        this.schedule_.findIndex((el) => el.scheduleKey.priority >= min) :
        this.schedule_.length;
    return end - begin;
  }

  // Returns true if there is a stream that would go before `id` in the
  // schedule.
  /**
   * @param {StreamId} streamId
   * @returns {boolean}
   */
  ShouldYield(streamId) {
    const stream = this.streams_[streamIdToKey(streamId)];
    if (!stream) {
      throw new ERR_INVALID_STATE('ID not registered');
    }

    if (this.schedule_.length === 0) {
      return false;
    }
    const next = this.schedule_[0];
    if (BTreeScheduler.StreamId(next) === streamId) {
      return false;
    }
    return next.scheduleKey.priority >= stream.priority;
  }

  // Returns the priority for `id`, or nullopt if stream is not registered.
  /**
   * @param {StreamId} id
   * @returns {SendOrder|undefined}
   */
  GetPriorityFor(id) {
    const it = this.streams_[streamIdToKey(id)];
    if (!it) {
      return undefined;
    }
    return it.priority;
  }

  // Pops the highest priority stream.  Will fail if the schedule is empty.
  PopFront() {
    if (this.schedule_.length === 0) {
      return undefined;
    }
    const scheduleIt = this.schedule_[0];
    // QUICHE_DCHECK(scheduleIt->second->second.scheduled());
    scheduleIt.fullStreamEntry.streamEntry.currentSequenceNumber = undefined;

    const result = BTreeScheduler.StreamId(scheduleIt);
    this.schedule_.shift();
    return result;
  }

  // Registers the specified stream with the supplied priority.  The stream must
  // not be already registered.
  /**
   * @param {StreamId} streamId
   * @param {Priority} priority
   */
  Register(streamId, priority) {
    if (this.streams_[streamIdToKey(streamId)]) {
      throw new ERR_INVALID_STATE('ID already registered');
    }
    this.streams_[streamIdToKey(streamId)] = new StreamEntry(priority.sendOrder);
  }
  // Unregisters a previously registered stream.
  /**
   * @param {StreamId} streamId
   */
  Unregister(streamId) {
    const it = /** @type {StreamEntry|undefined} */ (
      this.streams_[streamIdToKey(streamId)]
    );
    if (!it) {
      throw new ERR_INVALID_STATE('Stream not registered');
    }

    if (it.scheduled()) {
      this.DescheduleStream(it);
    }

    delete this.streams_[streamIdToKey(streamId)];
  }
  // Alters the priority of an already registered stream.
  /**
   * @param {StreamId} streamId
   * @param {SendOrder} newPriority
   * @returns {Error|undefined}
   */
  UpdatePriority(streamId, newPriority) {
    const stream = this.streams_[streamIdToKey(streamId)];
    if (!stream) {
      return new ERR_INVALID_STATE('ID not registered');
    }

    let sequenceNumber;
    if (stream.scheduled()) {
      const oldEntry = this.DescheduleStream(stream);
      sequenceNumber = oldEntry.scheduleKey.sequenceNumber;
      // QUICHE_DCHECK_EQ(oldEntry->second, &*it);
    }

    stream.priority = newPriority;
    if (sequenceNumber) {
      this.schedule_.push({
        scheduleKey: { priority: stream.priority, sequenceNumber },
        fullStreamEntry: {
          iD: streamId,
          streamEntry: stream,
        },
      });
      this.schedule_.sort(compareFullStreamEntries);
    }
  }

  // Adds the `stream` into the schedule if it's not already there.

  /**
   * @param {StreamId} streamId
   * @returns {Error|undefined}
   */
  Schedule(streamId) {
    const streamIt = this.streams_[streamIdToKey(streamId)];
    if (!streamIt) {
      return new ERR_INVALID_STATE('ID not registered');
    }
    if (streamIt.scheduled()) {
      return;
    }
    const newElement = {
      scheduleKey: {
        priority: streamIt.priority,
        sequenceNumber: --this.currentWriteSequenceNumber_,
      },
      fullStreamEntry: {
        iD: streamId,
        streamEntry: streamIt,
      },
    };
    this.schedule_.push(newElement);
    this.schedule_.sort(compareFullStreamEntries);

    streamIt.currentSequenceNumber = newElement.scheduleKey.sequenceNumber;
  }
  // Deschedules a stream that is known to be currently scheduled.

  /**
   * @param {StreamId} streamId
   */
  Deschedule(streamId) {
    const stream = this.streams_[streamIdToKey(streamId)];
    if (!stream) {
      throw new ERR_INVALID_STATE('Stream not registered');
    }

    if (!stream.scheduled()) {
      throw new ERR_INVALID_STATE('Stream not scheduled');
    }
    this.DescheduleStream(stream);
    stream.currentSequenceNumber = undefined;
  }
  // Returns true if `stream` is in the schedule.

  /**
   * @param {StreamId} streamId
   * @returns {boolean}
   */
  IsScheduled(streamId) {
    const streamIt = this.streams_[streamIdToKey(streamId)];
    if (!streamIt) {
      return false;
    }
    return streamIt.scheduled();
  }

  /*
  using FullScheduleEntry = std::pair<const ScheduleKey, FullStreamEntry*>;
  using ScheduleIterator =
      typename absl::btree_map<ScheduleKey, FullStreamEntry*>::const_iterator; */

  // Convenience method to get the stream ID for a schedule entry.

  /**
   * @param {{scheduleKey: ScheduleKey, fullStreamEntry: FullStreamEntry}} entry
   * @returns {StreamId}
   */
  static StreamId(entry) {
    return entry.fullStreamEntry.iD;
  }

  // Removes a stream from the schedule, and returns the old entry if it were
  // present.
  /**
   * @param {StreamEntry} entry
   * @returns {{scheduleKey: ScheduleKey, fullStreamEntry: FullStreamEntry}}
   */
  DescheduleStream(entry) {
    // QUICHE_DCHECK(entry.scheduled());
    const it = this.schedule_.findIndex(
      (el) =>
        entry.priority === el.scheduleKey.priority &&
        entry.currentSequenceNumber ===
          el.fullStreamEntry.streamEntry.currentSequenceNumber,
    );

    if (it === -1) {
      throw new ERR_INVALID_STATE(
        'Calling DescheduleStream() on an entry that is not in the schedule at ' +
          'the expected key.',
      );
    }
    const result = this.schedule_[it];
    this.schedule_.splice(it, 1);
    return result;
  }
}

class PriorityScheduler {
  constructor() {
    //  using PerGroupScheduler = quiche:: BTreeScheduler<StreamId, SendOrder>;
    // using GroupSchedulerPair = std:: pair<const SendGroupId, PerGroupScheduler>;

    // Round-robin schedule for the groups.
    this.activeGroups_ = new BTreeScheduler(); // SendGroupId, SinglePriority
    // Map group ID to the scheduler for the group in question.
    /**
     * @type {{[key: string]: BTreeScheduler}}
     */
    this.perGroupSchedulers_ = {}; // absl:: node_hash_map < SendGroupId, PerGroupScheduler >
    // Map stream ID to a pointer to the entry in `perGroupSchedulers_`.
    /**
     * @type {{[key: string]: {sendGroupId: SendGroupId, perGroupScheduler: BTreeScheduler }}}
     */
    this.streamToGroupMap_ = {}; // absl:: flat_hash_map < StreamId, GroupSchedulerPair *>
  }

  // Returns true if there are any streams registered.
  HasRegistered() {
    return this.activeGroups_.HasRegistered();
  }
  // Returns true if there are any streams scheduled.
  HasScheduled() {
    return this.activeGroups_.HasScheduled();
  }

  // Returns the number of currently scheduled streams.
  NumScheduled() {
    let total = 0;
    for (const { 1: groupScheduler } of ObjectEntries(this.perGroupSchedulers_)) {
      total += groupScheduler.NumScheduled();
    }
    return total;
  }

  // Registers the specified stream with the supplied priority.  The stream must
  // not be already registered.
  /**
   * @param {StreamId} streamId
   * @param {Priority} priority
   */
  Register(streamId, priority) {
    if (this.streamToGroupMap_[streamIdToKey(streamId)]) {
      throw new ERR_INVALID_STATE('Provided stream ID already registered');
    }
    if (!this.perGroupSchedulers_[sendGroupIdToKey(priority.sendGroupId)]) {
      this.perGroupSchedulers_[sendGroupIdToKey(priority.sendGroupId)] =
        new BTreeScheduler();
      this.activeGroups_.Register(priority.sendGroupId, priority); // TODO, may be we have to add a scheduler
    }
    const scheduler =
      this.perGroupSchedulers_[sendGroupIdToKey(priority.sendGroupId)];
    this.streamToGroupMap_[streamIdToKey(streamId)] = {
      sendGroupId: priority.sendGroupId,
      perGroupScheduler: scheduler,
    };
    scheduler.Register(streamId, priority);
  }
  // Unregisters a previously registered stream.
  /**
   * @param {StreamId} streamId
   */
  Unregister(streamId) {
    const stream = this.streamToGroupMap_[streamIdToKey(streamId)];
    if (!stream) {
      throw new ERR_INVALID_STATE('Stream ID not registered');
    }
    const groupId = stream.sendGroupId;
    const groupScheduler = stream.perGroupScheduler;
    delete this.streamToGroupMap_[streamIdToKey(streamId)];
    groupScheduler.Unregister(streamId);

    // Clean up the group if there are no more streams associated with it.
    if (!groupScheduler.HasRegistered()) {
      delete this.perGroupSchedulers_[sendGroupIdToKey(groupId)];
      this.activeGroups_.Unregister(groupId);
    }
  }
  // Alters the priority of an already registered stream.
  /**
   * @param {StreamId} streamId
   * @param {number} newSendOrder
   * @returns {Error|undefined}
   */
  UpdateSendOrder(streamId, newSendOrder) {
    const scheduler = this.SchedulerForStream(streamId);
    if (!scheduler) {
      throw new ERR_INVALID_STATE('Stream ID not registered');
    }
    return scheduler.UpdatePriority(streamId, newSendOrder);
  }

  /**
   * @param {StreamId} streamId
   * @param {SendGroupId} newSendGroup
   */
  UpdateSendGroup(streamId, newSendGroup) {
    const scheduler = this.SchedulerForStream(streamId);
    if (!scheduler) {
      throw new ERR_INVALID_STATE('Stream ID not registered');
    }
    const isScheduled = scheduler.IsScheduled(streamId);
    const sendOrder = scheduler.GetPriorityFor(streamId);
    if (sendOrder == null) {
      throw new ERR_INVALID_STATE(
        'Stream registered at the top level scheduler, but not at the per-group one',
      );
    }
    this.Unregister(streamId);

    this.Register(streamId, { sendGroupId: newSendGroup, sendOrder });
    if (isScheduled) {
      this.Schedule(streamId);
    }
  }

  // Returns true if there is a stream that would go before `id` in the
  // schedule.
  /**
   * @param {StreamId} streamId
   * @returns {boolean}
   */
  ShouldYield(streamId) {
    const stream = this.streamToGroupMap_[streamIdToKey(streamId)];
    if (!stream) {
      throw new ERR_INVALID_STATE('Stream ID not registered');
    }
    const { sendGroupId, perGroupScheduler } = stream;

    const perGroupResult = this.activeGroups_.ShouldYield(sendGroupId);
    if (perGroupResult) {
      return true;
    }

    return perGroupScheduler.ShouldYield(streamId);
  }

  // Returns the priority for `id`, or nullopt if stream is not registered.
  /**
   * @param {StreamId} streamId
   * @returns {{sendGroupId: SendGroupId, sendOrder: SendOrder}|undefined|null}
   */
  GetPriorityFor(streamId) {
    const stream = this.streamToGroupMap_[streamIdToKey(streamId)];
    if (!stream) {
      return null;
    }
    const { sendGroupId, perGroupScheduler } = stream;
    const sendOrder = perGroupScheduler.GetPriorityFor(streamId);
    if (!sendOrder) {
      return null;
    }
    return { sendGroupId, sendOrder };
  }

  // Pops the highest priority stream.  Will fail if the schedule is empty.
  PopFront() {
    const groupId = this.activeGroups_.PopFront();
    if (typeof groupId === 'undefined') {
      return undefined;
    }

    const scheduler = this.perGroupSchedulers_[sendGroupIdToKey(groupId)];
    if (!scheduler) {
      throw new ERR_INVALID_STATE('Scheduled a group with no per-group scheduler attached');
    }
    const result = scheduler.PopFront();
    if (typeof result === 'undefined') {
      return undefined;
    }

    // Reschedule the group if it has more active streams in it.
    if (scheduler.HasScheduled()) {
      this.activeGroups_.Schedule(groupId);
    }
    return result;
  }

  // Adds `stream` to the schedule if it's not already there.
  /**
   * @param {StreamId} streamId
   * @returns {Error|undefined}
   */
  Schedule(streamId) {
    const it = this.streamToGroupMap_[streamIdToKey(streamId)];
    if (!it) {
      return new ERR_INVALID_STATE('Stream ID not registered');
    }
    const { sendGroupId, perGroupScheduler } = it;
    this.activeGroups_.Schedule(sendGroupId);
    return perGroupScheduler.Schedule(streamId);
  }
  // Returns true if `stream` is in the schedule.
  /**
   * @param {StreamId} streamId
   * @returns {boolean}
   */
  IsScheduled(streamId) {
    const scheduler = this.SchedulerForStream(streamId);
    if (!scheduler) {
      return false;
    }
    return scheduler.IsScheduled(streamId);
  }

  /**
   * @param {StreamId} streamId
   * @returns {BTreeScheduler|undefined}
   */
  SchedulerForStream(streamId) {
    const it = this.streamToGroupMap_[streamIdToKey(streamId)];
    if (!it) {
      return undefined;
    }
    return it.perGroupScheduler;
  }
}

exports.PriorityScheduler = PriorityScheduler;
