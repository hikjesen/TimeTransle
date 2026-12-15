import {
  useEffect,
  useState,
  type ComponentProps,
  type PointerEvent as ReactPointerEvent,
} from 'react';

import { ClockDial } from '../ClockDial/ClockDial';
import styles from './ClockDialLift.module.css';

export type ClockDialLiftProps = ComponentProps<typeof ClockDial> & { hoverLocked?: boolean };

export function ClockDialLift({ hoverLocked, ...props }: ClockDialLiftProps) {
  const [pressed, setPressed] = useState(false);

  // Press may start on the dial and end anywhere (pointer capture retargets
  // pointerup to the capturing SVG), so release is observed on the window.
  useEffect(() => {
    if (!pressed) {
      return;
    }
    const release = () => setPressed(false);
    window.addEventListener('pointerup', release);
    window.addEventListener('pointercancel', release);
    return () => {
      window.removeEventListener('pointerup', release);
      window.removeEventListener('pointercancel', release);
    };
  }, [pressed]);

  const handlePointerDown = (event: ReactPointerEvent<HTMLDivElement>) => {
    if (event.button === 0 && event.target instanceof Element && event.target.closest('svg')) {
      setPressed(true);
    }
  };

  return (
    <div
      data-hover-locked={hoverLocked || undefined}
      className={
        pressed ? `${styles.liftScope} ${styles.dragging}` : styles.liftScope
      }
      onPointerDown={handlePointerDown}
    >
      <ClockDial {...props} />
    </div>
  );
}
