//! Per-backend generational handles. Slots are permanently assigned a kind;
//! old close tokens cannot close a reused slot or change its type.
use crate::{abi::*, error::Error};

struct Slot<T> {
    generation: u32,
    kind: u32,
    parent: RsdkHandle,
    value: Option<T>,
}

pub struct Registry<T> {
    slots: Vec<Slot<T>>,
    pid: u32,
}

impl<T> Default for Registry<T> {
    fn default() -> Self {
        Self {
            slots: Vec::new(),
            pid: std::process::id(),
        }
    }
}

impl<T> Registry<T> {
    fn process(&self) -> Result<(), Error> {
        if self.pid != std::process::id() {
            return Err(Error::new(
                RSDK_ERR_HANDLE,
                "SDK registry inherited across fork",
            ));
        }
        Ok(())
    }
    fn index(&self, handle: u64, kind: u32) -> Result<usize, Error> {
        self.process()?;
        let index = (handle as u32)
            .checked_sub(1)
            .ok_or_else(|| Error::new(RSDK_ERR_HANDLE, "null handle"))?
            as usize;
        let generation = (handle >> 32) as u32;
        let slot = self
            .slots
            .get(index)
            .ok_or_else(|| Error::new(RSDK_ERR_HANDLE, "unknown handle"))?;
        if slot.kind != kind || generation == 0 || generation > slot.generation {
            return Err(Error::new(
                RSDK_ERR_HANDLE,
                "invalid handle kind or generation",
            ));
        }
        Ok(index)
    }
    pub fn insert(&mut self, kind: u32, parent: u64, value: T) -> Result<u64, Error> {
        self.process()?;
        // Parent must be a live, issued token of any kind.
        if parent != 0 {
            let index = (parent as u32)
                .checked_sub(1)
                .ok_or_else(|| Error::new(RSDK_ERR_HANDLE, "invalid parent"))?
                as usize;
            let slot = self
                .slots
                .get(index)
                .ok_or_else(|| Error::new(RSDK_ERR_HANDLE, "unknown parent"))?;
            if slot.value.is_none() || slot.generation != (parent >> 32) as u32 {
                return Err(Error::new(RSDK_ERR_HANDLE, "closed parent"));
            }
        }
        if let Some((index, slot)) = self
            .slots
            .iter_mut()
            .enumerate()
            .find(|(_, s)| s.kind == kind && s.value.is_none() && s.generation < u32::MAX)
        {
            slot.generation += 1;
            slot.parent = parent;
            slot.value = Some(value);
            return Ok((u64::from(slot.generation) << 32) | (index as u64 + 1));
        }
        if self.slots.len() >= u32::MAX as usize {
            return Err(Error::new(RSDK_ERR_RESOURCE, "handle registry exhausted"));
        }
        self.slots
            .try_reserve(1)
            .map_err(|_| Error::new(RSDK_ERR_RESOURCE, "handle allocation failed"))?;
        self.slots.push(Slot {
            generation: 1,
            kind,
            parent,
            value: Some(value),
        });
        Ok((1u64 << 32) | self.slots.len() as u64)
    }
    pub fn get(&self, handle: u64, kind: u32) -> Result<&T, Error> {
        let index = self.index(handle, kind)?;
        let slot = &self.slots[index];
        if slot.generation != (handle >> 32) as u32 {
            return Err(Error::new(RSDK_ERR_HANDLE, "stale handle"));
        }
        slot.value
            .as_ref()
            .ok_or_else(|| Error::new(RSDK_ERR_HANDLE, "closed handle"))
    }
    pub fn release(&mut self, handle: u64, kind: u32) -> Result<(), Error> {
        let index = self.index(handle, kind)?;
        if self.slots[index].generation != (handle >> 32) as u32 {
            return Ok(());
        }
        if self
            .slots
            .iter()
            .any(|s| s.value.is_some() && s.parent == handle)
        {
            return Err(Error::new(
                RSDK_ERR_HANDLE,
                "handle still has live children",
            ));
        }
        self.slots[index].value.take();
        Ok(())
    }

    pub fn get_mut(&mut self, handle: u64, kind: u32) -> Result<&mut T, Error> {
        let index = self.index(handle, kind)?;
        if self.slots[index].generation != (handle >> 32) as u32 {
            return Err(Error::new(RSDK_ERR_HANDLE, "stale handle"));
        }
        self.slots[index]
            .value
            .as_mut()
            .ok_or_else(|| Error::new(RSDK_ERR_HANDLE, "closed handle"))
    }

    pub fn children(&self, parent: u64) -> Vec<(u64, u32)> {
        self.slots
            .iter()
            .enumerate()
            .filter_map(|(i, s)| {
                (s.value.is_some() && s.parent == parent)
                    .then_some(((u64::from(s.generation) << 32) | (i as u64 + 1), s.kind))
            })
            .collect()
    }

    pub fn release_tree(&mut self, handle: u64, kind: u32) -> Result<(), Error> {
        let index = self.index(handle, kind)?;
        if self.slots[index].generation != (handle >> 32) as u32
            || self.slots[index].value.is_none()
        {
            return Ok(());
        }
        for (child, child_kind) in self.children(handle) {
            self.release_tree(child, child_kind)?;
        }
        self.release(handle, kind)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn stale_close_cannot_release_reused_slot() {
        let mut registry = Registry::default();
        let old = registry.insert(1, 0, 7).unwrap();
        registry.release(old, 1).unwrap();
        let new = registry.insert(1, 0, 9).unwrap();
        assert_ne!(old, new);
        assert!(registry.get(old, 1).is_err());
        registry.release(old, 1).unwrap();
        assert_eq!(*registry.get(new, 1).unwrap(), 9);
        assert!(registry.release(new, 2).is_err());
        assert!(registry.release(0, 1).is_err());
        assert!(registry.release(u64::MAX, 1).is_err());
    }
    #[test]
    fn result_tree_release_invalidates_lobs_and_chunks_but_not_reused_handles() {
        let mut r = Registry::default();
        let result = r.insert(3, 0, 1).unwrap();
        let lob = r.insert(4, result, 2).unwrap();
        let chunk = r.insert(3, lob, 3).unwrap();
        r.release_tree(result, 3).unwrap();
        assert!(r.get(lob, 4).is_err());
        assert!(r.get(chunk, 3).is_err());
        let new_result = r.insert(3, 0, 4).unwrap();
        r.release_tree(result, 3).unwrap();
        assert_eq!(*r.get(new_result, 3).unwrap(), 4);
        assert!(r.release_tree(result, 4).is_err());
    }
    #[test]
    fn parent_close_is_atomic_and_slots_retire_on_generation_exhaustion() {
        let mut registry = Registry::default();
        let parent = registry.insert(1, 0, 1).unwrap();
        let child = registry.insert(2, parent, 2).unwrap();
        assert!(registry.release(parent, 1).is_err());
        assert_eq!(*registry.get(parent, 1).unwrap(), 1);
        registry.release(child, 2).unwrap();
        registry.release(parent, 1).unwrap();
        assert!(registry.insert(2, parent, 3).is_err());
        registry.slots[0].generation = u32::MAX;
        let next = registry.insert(1, 0, 4).unwrap();
        assert_ne!(next as u32, parent as u32);
    }
}
